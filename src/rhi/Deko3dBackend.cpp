#include "rhi/Deko3dBackend.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace winter::rhi {

namespace {

inline constexpr std::uint32_t align_up(std::uint32_t v, std::uint32_t a) noexcept {
    return (v + a - 1u) & ~(a - 1u);
}

inline constexpr std::uint32_t format_bpp(TextureFormat fmt) noexcept {
    return (fmt == TextureFormat::R8) ? 1u : 4u;
}

#ifdef __SWITCH__
// Tegra X1 GM20B has non-coherent L2 between CPU writes and GPU reads: every CPU-written
// GPU-read block (descriptors, samplers, command lists, dynamic vertex/index/UBO/staging ring)
// MUST be CpuUncached | GpuUncached so GPU never reads stale L2 lines across frame reuse.
constexpr std::uint32_t kCpuWrittenMemFlags =
    DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached;
constexpr std::uint32_t kDescBarrierFlags =
    DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache | DkInvalidateFlags_Shader;
constexpr std::uint32_t kUploadBarrierFlags =
    DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache | DkInvalidateFlags_Shader;
constexpr std::uint32_t kSameFrameCopyBarrierFlags =
    DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache;

constexpr DkBlendFactor to_dk_blend_factor(Deko3dBackend::BlendFactorTag tag) noexcept {
    switch (tag) {
    case Deko3dBackend::BlendFactorTag::Zero:        return DkBlendFactor_Zero;
    case Deko3dBackend::BlendFactorTag::One:         return DkBlendFactor_One;
    case Deko3dBackend::BlendFactorTag::SrcAlpha:    return DkBlendFactor_SrcAlpha;
    case Deko3dBackend::BlendFactorTag::InvSrcAlpha: return DkBlendFactor_InvSrcAlpha;
    case Deko3dBackend::BlendFactorTag::DstAlpha:    return DkBlendFactor_DstAlpha;
    case Deko3dBackend::BlendFactorTag::DstColor:    return DkBlendFactor_DstColor;
    case Deko3dBackend::BlendFactorTag::InvSrcColor: return DkBlendFactor_InvSrcColor;
    }
    return DkBlendFactor_One;
}

constexpr const char* kShaderNames[5] = {
    "ui_sprite_vsh.dksh",
    "ui_sprite_fsh.dksh",
    "mv_quad_vsh.dksh",
    "mv_quad_fsh.dksh",
    "mv_tone_fsh.dksh",
};

struct alignas(16) MvQuadFragUbo {
    float uv_clamp[4]{};
    float tone[4]{};        // rgb additive offset [-1, 1], w = gray amount [0, 1]
    float blend_color[4]{}; // rgb blend colour, w = blend amount [0, 1]
    float flags[4]{};       // x = is_solid, yzw = unused
};
static_assert(sizeof(MvQuadFragUbo) == 64);

struct alignas(16) MvToneFragUbo {
    float uv_clamp[4]{};
    float row_r[4]{};  // colour matrix rows (coefficients on r, g, b, a)
    float row_g[4]{};
    float row_b[4]{};
    float row_a[4]{};
    float offset[4]{}; // colour matrix column 4 (normalized offsets)
    float flags[4]{};  // x = is_solid, y = matrix mix amount (PIXI uAlpha)
};
static_assert(sizeof(MvToneFragUbo) == 112);

struct alignas(16) SpriteVertUbo {
    float viewport[4]{};
};
static_assert(sizeof(SpriteVertUbo) == 16);

struct alignas(16) SpriteFragUbo {
    float params[4]{};
    float rclip_bounds[4]{};
    float rclip_params[4]{};
};
static_assert(sizeof(SpriteFragUbo) == 48);

bool load_binary_file(const std::string& path, std::vector<std::uint8_t>& out) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return false;
    }
    const long sz = std::ftell(fp);
    if (sz <= 0) {
        std::fclose(fp);
        return false;
    }
    std::rewind(fp);
    out.resize(static_cast<std::size_t>(sz));
    const std::size_t rd = std::fread(out.data(), 1u, out.size(), fp);
    std::fclose(fp);
    return rd == out.size();
}
#endif

} // namespace

Deko3dBackend::~Deko3dBackend() {
    shutdown();
}

std::size_t Deko3dBackend::retired_textures() const noexcept {
    std::size_t total = 0u;
    for (const FrameSlot& f : slots_) {
        total += f.retired.size();
    }
    return total;
}

std::size_t Deko3dBackend::count_pending_reclaim_descs() const noexcept {
    std::size_t total = 0u;
    for (const FrameSlot& f : slots_) {
        total += f.retired.size();
        total += f.deferred_destroy_handles.size();
    }
    return total;
}

#ifdef __SWITCH__
void Deko3dBackend::dk_debug_cb(void* user, const char* /*ctx*/, DkResult res, const char* /*msg*/) {
    if (user && res != DkResult_Success) {
        static_cast<Deko3dBackend*>(user)->failed_ = true;
    }
}

void Deko3dBackend::cmdbuf_add_mem_cb(void* user, DkCmdBuf cmdbuf, std::size_t min_req_size) noexcept {
    auto* slot = static_cast<FrameSlot*>(user);
    if (!slot || !slot->owner || !slot->owner->device_ || !cmdbuf) return;
    Deko3dBackend& self = *slot->owner;
    constexpr std::size_t kMaxOverflowChunk = 8u * 1024u * 1024u;
    if (min_req_size > kMaxOverflowChunk) {
        self.failed_ = true;
        return;
    }
    const std::uint32_t sz = align_up(
        static_cast<std::uint32_t>(std::max<std::size_t>(min_req_size, kCmdOverflowChunkBytes)),
        DK_MEMBLOCK_ALIGNMENT);
    void* backing = nullptr;
    DkMemBlock blk = self.alloc_aligned_block(sz, kCpuWrittenMemFlags, backing);
    if (!blk) {
        self.failed_ = true;
        return;
    }
    try {
        slot->cmd_overflow.push_back(CmdOverflowChunk{blk, backing});
    } catch (...) {
        free_aligned_block(blk, backing);
        self.failed_ = true;
        return;
    }
    dkCmdBufAddMemory(cmdbuf, blk, 0u, sz);
}

void Deko3dBackend::release_cmd_overflow(FrameSlot& slot) noexcept {
    for (CmdOverflowChunk& ch : slot.cmd_overflow) {
        free_aligned_block(ch.mem, ch.backing);
    }
    slot.cmd_overflow.clear();
}

DkMemBlock Deko3dBackend::alloc_aligned_block(std::uint32_t bytes, std::uint32_t flags, void*& out_backing) {
    out_backing = nullptr;
    const std::uint32_t aligned_sz = align_up(std::max(bytes, 4096u), DK_MEMBLOCK_ALIGNMENT);
    void* mem = ::aligned_alloc(DK_MEMBLOCK_ALIGNMENT, aligned_sz);
    if (!mem) return nullptr;

    DkMemBlockMaker m{};
    dkMemBlockMakerDefaults(&m, device_, aligned_sz);
    m.flags = flags;
    m.storage = mem;
    DkMemBlock blk = dkMemBlockCreate(&m);
    if (!blk) {
        std::free(mem);
        return nullptr;
    }
    out_backing = mem;
    return blk;
}

void Deko3dBackend::free_aligned_block(DkMemBlock& blk, void*& backing) noexcept {
    if (blk) {
        dkMemBlockDestroy(blk);
        blk = nullptr;
    }
    if (backing) {
        std::free(backing);
        backing = nullptr;
    }
}

void Deko3dBackend::write_image_descriptor(std::uint32_t desc_id, const DkImage& img, TextureFormat fmt) {
    DkImageView v{};
    dkImageViewDefaults(&v, &img);
    if (fmt == TextureFormat::R8) {
        // Replicate R across RGB so both R8 glyph (.r) and R8 rule-mask (.rgb luminance) work identically.
        v.swizzle[0] = DkImageSwizzle_Red;
        v.swizzle[1] = DkImageSwizzle_Red;
        v.swizzle[2] = DkImageSwizzle_Red;
        v.swizzle[3] = DkImageSwizzle_One;
    }
    dkImageDescriptorInitialize(&img_descs_[desc_id], &v, false, false);
    descriptors_dirty_ = true;
}

bool Deko3dBackend::alloc_offscreen(OffscreenTarget& dst, std::uint32_t w, std::uint32_t h,
                                    std::uint32_t desc_id) {
    dst = OffscreenTarget{};
    DkImageLayoutMaker lm{};
    dkImageLayoutMakerDefaults(&lm, device_);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    if (needs_one_gob_tile_fix(static_cast<int>(h))) {
        lm.flags |= DkImageFlags_CustomTileSize;
        lm.tileSize = DkTileSize_OneGob;
    } else {
        lm.flags |= DkImageFlags_HwCompression;
    }
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = w;
    lm.dimensions[1] = h;
    DkImageLayout layout{};
    dkImageLayoutInitialize(&layout, &lm);

    const std::uint32_t sz = align_up(static_cast<std::uint32_t>(dkImageLayoutGetSize(&layout)),
                                      DK_MEMBLOCK_ALIGNMENT);
    dst.mem = alloc_aligned_block(sz, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, dst.backing);
    if (!dst.mem) return false;

    dkImageInitialize(&dst.image, &layout, dst.mem, 0u);
    dst.w = w;
    dst.h = h;
    dst.desc_id = desc_id;
    write_image_descriptor(desc_id, dst.image, TextureFormat::RGBA8);
    return true;
}

DkGpuAddr Deko3dBackend::push_dyn_data(FrameSlot& slot, const void* data, std::uint32_t size,
                                       std::uint32_t align, bool zero_fill) {
    const std::uint32_t off = align_up(slot.dyn_cursor, align);
    if (static_cast<std::uint64_t>(off) + size > dyn_capacity_) {
        return 0u;
    }
    if (size > 0u) {
        if (zero_fill || !data) {
            std::memset(slot.dyn_cpu + off, 0, size);
        } else {
            std::memcpy(slot.dyn_cpu + off, data, size);
        }
    }
    slot.dyn_cursor = off + size;
    return slot.dyn_gpu + off;
}
#endif

std::size_t Deko3dBackend::image_slab_count() const noexcept {
    std::size_t active = 0u;
    for (const ImageSlab& s : image_slabs_) {
        if (s.size > 0u) ++active;
    }
    return active;
}

std::size_t Deko3dBackend::small_image_slab_count() const noexcept {
    std::size_t active = 0u;
    for (const ImageSlab& s : image_slabs_) {
        if (s.size > 0u && s.tier == SlabTier::Small) ++active;
    }
    return active;
}

std::size_t Deko3dBackend::large_image_slab_count() const noexcept {
    std::size_t active = 0u;
    for (const ImageSlab& s : image_slabs_) {
        if (s.size > 0u && s.tier == SlabTier::Large) ++active;
    }
    return active;
}

std::size_t Deko3dBackend::descriptor_frame_headroom() const noexcept {
    if (max_dyn_descs_ <= kDescriptorPressureThreshold) {
        return max_dyn_descs_ / 2u;
    }
    const std::size_t half_pool = max_dyn_descs_ / 2u;
    return std::min(kDescriptorFrameHeadroom,
                    std::max(kDescriptorPressureThreshold, half_pool));
}

bool Deko3dBackend::is_slab_empty(const ImageSlab& slab) noexcept {
    return slab.size > 0u && slab.free_ranges.size() == 1u &&
           slab.free_ranges[0].offset == 0u && slab.free_ranges[0].size == slab.size;
}

void Deko3dBackend::release_slab(ImageSlab& slab) noexcept {
    if (slab.size == 0u) return;
    committed_slab_bytes_ = (committed_slab_bytes_ >= slab.size)
        ? (committed_slab_bytes_ - slab.size)
        : 0u;
#ifdef __SWITCH__
    free_aligned_block(slab.mem, slab.backing);
#endif
    slab.size = 0u;
    slab.free_ranges.clear();
}

bool Deko3dBackend::alloc_image_slab(std::uint32_t bytes, std::uint32_t alignment,
                                     int& out_slab_index, std::uint32_t& out_offset,
                                     std::uint32_t& out_alloc_size) {
    out_slab_index = -1;
    out_offset = 0u;
    out_alloc_size = 0u;

    const std::uint32_t small_slab_bytes =
        full_ram_mode_ ? kFullSmallImageSlabBytes : kAppletSmallImageSlabBytes;
    const std::uint32_t large_slab_bytes =
        full_ram_mode_ ? kFullLargeImageSlabBytes : kAppletLargeImageSlabBytes;
    const std::uint32_t eff_align = std::max<std::uint32_t>(alignment, 512u);
    const std::uint32_t eff_size = align_up(std::max<std::uint32_t>(bytes, 4096u), eff_align);
    if (eff_size > large_slab_bytes / 2u) {
        return false;
    }

    const SlabTier target_tier =
        (eff_size <= kSmallImageSlabThresholdBytes) ? SlabTier::Small : SlabTier::Large;
    const std::uint32_t slab_bytes =
        (target_tier == SlabTier::Small) ? small_slab_bytes : large_slab_bytes;

    auto try_slab = [&](std::size_t si) -> bool {
        ImageSlab& slab = image_slabs_[si];
        if (slab.size == 0u || slab.tier != target_tier) return false;
        for (std::size_t ri = 0u; ri < slab.free_ranges.size(); ++ri) {
            const SlabFreeRange r = slab.free_ranges[ri];
            const std::uint32_t aligned_off = align_up(r.offset, eff_align);
            if (aligned_off < r.offset) continue; // overflow guard
            const std::uint64_t end_off = static_cast<std::uint64_t>(aligned_off) + eff_size;
            const std::uint64_t range_end = static_cast<std::uint64_t>(r.offset) + r.size;
            if (end_off > range_end) continue;

            const std::uint32_t lead = aligned_off - r.offset;
            const std::uint32_t tail = static_cast<std::uint32_t>(range_end - end_off);
            if (lead > 0u && tail > 0u) {
                slab.free_ranges[ri] = SlabFreeRange{r.offset, lead};
                slab.free_ranges.insert(slab.free_ranges.begin() + static_cast<std::ptrdiff_t>(ri + 1u),
                                        SlabFreeRange{static_cast<std::uint32_t>(end_off), tail});
            } else if (lead > 0u) {
                slab.free_ranges[ri] = SlabFreeRange{r.offset, lead};
            } else if (tail > 0u) {
                slab.free_ranges[ri] = SlabFreeRange{static_cast<std::uint32_t>(end_off), tail};
            } else {
                slab.free_ranges.erase(slab.free_ranges.begin() + static_cast<std::ptrdiff_t>(ri));
            }
            out_slab_index = static_cast<int>(si);
            out_offset = aligned_off;
            out_alloc_size = eff_size;
            ++image_slab_allocations_;
            if (target_tier == SlabTier::Small) {
                ++small_slab_allocations_;
            } else {
                ++large_slab_allocations_;
            }
            return true;
        }
        return false;
    };

    for (std::size_t si = 0u; si < image_slabs_.size(); ++si) {
        if (try_slab(si)) return true;
    }

    // Enforce total committed slab cap (strictly <= 64 MiB in Applet mode / <= 384 MiB Full-RAM).
    // Before rejecting a new slab, reclaim any 100%-empty warm slabs from either tier first.
    const std::size_t cap_bytes = committed_slab_cap_bytes();
    if (committed_slab_bytes_ + slab_bytes > cap_bytes) {
        for (ImageSlab& s : image_slabs_) {
            if (is_slab_empty(s)) {
                release_slab(s);
                if (committed_slab_bytes_ + slab_bytes <= cap_bytes) break;
            }
        }
        if (committed_slab_bytes_ + slab_bytes > cap_bytes) {
            return false;
        }
    }

    // Reuse an empty (previously released) slab slot or append up to kMaxImageSlabs.
    std::size_t slot_idx = image_slabs_.size();
    for (std::size_t si = 0u; si < image_slabs_.size(); ++si) {
        if (image_slabs_[si].size == 0u) {
            slot_idx = si;
            break;
        }
    }
    if (slot_idx == image_slabs_.size()) {
        if (image_slabs_.size() >= kMaxImageSlabs) return false;
        image_slabs_.emplace_back();
    }

    ImageSlab& ns = image_slabs_[slot_idx];
#ifdef __SWITCH__
    ns.mem = alloc_aligned_block(slab_bytes, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, ns.backing);
    if (!ns.mem) {
        ns.size = 0u;
        ns.free_ranges.clear();
        return false;
    }
#endif
    ns.tier = target_tier;
    ns.size = slab_bytes;
    ns.free_ranges.clear();
    ns.free_ranges.push_back(SlabFreeRange{0u, slab_bytes});
    committed_slab_bytes_ += slab_bytes;
    return try_slab(slot_idx);
}

void Deko3dBackend::free_image_slab(int slab_index, std::uint32_t offset, std::uint32_t size) noexcept {
    if (slab_index < 0 || static_cast<std::size_t>(slab_index) >= image_slabs_.size() || size == 0u) {
        return;
    }
    ImageSlab& slab = image_slabs_[static_cast<std::size_t>(slab_index)];
    if (slab.size == 0u) return;

    auto& ranges = slab.free_ranges;
    auto it = std::lower_bound(ranges.begin(), ranges.end(), offset,
                               [](const SlabFreeRange& r, std::uint32_t off) noexcept {
                                   return r.offset < off;
                               });
    it = ranges.insert(it, SlabFreeRange{offset, size});

    // Coalesce with next free range if contiguous.
    if (it + 1 != ranges.end() && it->offset + it->size == (it + 1)->offset) {
        it->size += (it + 1)->size;
        ranges.erase(it + 1);
    }
    // Coalesce with previous free range if contiguous.
    if (it != ranges.begin()) {
        auto prev = it - 1;
        if (prev->offset + prev->size == it->offset) {
            prev->size += it->size;
            ranges.erase(it);
        }
    }

    // Keep at most 1 warm 100%-empty slab per tier (and in Applet mode release any 100%-empty
    // slab immediately once committed backing exceeds half the Applet slab cap).
    if (is_slab_empty(slab)) {
        std::size_t empty_in_tier = 0u;
        for (const ImageSlab& s : image_slabs_) {
            if (s.tier == slab.tier && is_slab_empty(s)) ++empty_in_tier;
        }
        const bool applet_over_half =
            !full_ram_mode_ && (committed_slab_bytes_ > committed_slab_cap_bytes() / 2u);
        if (empty_in_tier > 1u || applet_over_half) {
            release_slab(slab);
        }
    }
}

void Deko3dBackend::destroy_all_image_slabs() noexcept {
    for (ImageSlab& slab : image_slabs_) {
        release_slab(slab);
    }
    image_slabs_.clear();
    committed_slab_bytes_ = 0u;
}

void Deko3dBackend::drain_retired(FrameSlot& slot) {
    if (slot.retired.empty()) return;
    for (RetiredResource& rr : slot.retired) {
        if (rr.slab_index >= 0) {
            free_image_slab(rr.slab_index, rr.slab_offset, rr.slab_alloc_size);
        } else {
#ifdef __SWITCH__
            free_aligned_block(rr.mem, rr.backing);
#endif
        }
#ifdef __SWITCH__
        if (img_descs_ && rr.desc_id >= kDynDescBase && rr.desc_id < kMaxDescs) {
            std::memset(&img_descs_[rr.desc_id], 0, sizeof(DkImageDescriptor));
            descriptors_dirty_ = true;
        }
#endif
        if (rr.desc_id >= kDynDescBase && rr.desc_id < kMaxDescs) {
            free_descs_.push_back(rr.desc_id);
        }
    }
    slot.retired.clear();
}

void Deko3dBackend::retire_texture_entry(GpuTex&& t) {
    const std::uint32_t prev_slot = (cur_slot_ + kFrameSlots - 1u) % kFrameSlots;
    RetiredResource rr{};
    rr.desc_id = t.desc_id;
    rr.slab_index = t.slab_index;
    rr.slab_offset = t.slab_offset;
    rr.slab_alloc_size = t.slab_alloc_size;
#ifdef __SWITCH__
    rr.mem = t.mem;
    rr.backing = t.backing;
    t.mem = nullptr;
    t.backing = nullptr;
#endif

    if (in_frame_) {
        slots_[cur_slot_].retired.push_back(rr);
    } else if (slots_[prev_slot].fence_armed) {
        slots_[prev_slot].retired.push_back(rr);
    } else if (slots_[cur_slot_].fence_armed) {
        slots_[cur_slot_].retired.push_back(rr);
    } else {
        if (rr.slab_index >= 0) {
            free_image_slab(rr.slab_index, rr.slab_offset, rr.slab_alloc_size);
        } else {
#ifdef __SWITCH__
            free_aligned_block(rr.mem, rr.backing);
#endif
        }
#ifdef __SWITCH__
        if (img_descs_ && rr.desc_id >= kDynDescBase && rr.desc_id < kMaxDescs) {
            std::memset(&img_descs_[rr.desc_id], 0, sizeof(DkImageDescriptor));
            descriptors_dirty_ = true;
        }
#endif
        if (rr.desc_id >= kDynDescBase && rr.desc_id < kMaxDescs) {
            free_descs_.push_back(rr.desc_id);
        }
    }
}

void Deko3dBackend::finalize_deferred_destroys(FrameSlot& slot) {
    if (slot.deferred_destroy_handles.empty()) return;
    for (TextureHandle h : slot.deferred_destroy_handles) {
        auto it = textures_.find(h);
        if (it == textures_.end()) continue;
        GpuTex t = it->second;
        textures_.erase(it);
        if (t.dynamic_lru) {
            dynamic_vram_bytes_ = (dynamic_vram_bytes_ >= t.storage_bytes)
                ? (dynamic_vram_bytes_ - t.storage_bytes)
                : 0u;
            if (t.pending_destroy) {
                pending_destroy_dynamic_vram_bytes_ =
                    (pending_destroy_dynamic_vram_bytes_ >= t.storage_bytes)
                        ? (pending_destroy_dynamic_vram_bytes_ - t.storage_bytes)
                        : 0u;
            }
        }
        std::erase_if(pending_uploads_, [h](const PendingSubUpload& u) { return u.handle == h; });
        RetiredResource rr{};
        rr.desc_id = t.desc_id;
        rr.slab_index = t.slab_index;
        rr.slab_offset = t.slab_offset;
        rr.slab_alloc_size = t.slab_alloc_size;
#ifdef __SWITCH__
        rr.mem = t.mem;
        rr.backing = t.backing;
#endif
        slot.retired.push_back(rr);
    }
    slot.deferred_destroy_handles.clear();
}

bool Deko3dBackend::has_other_armed_fence() const noexcept {
    for (std::uint32_t i = 0u; i < kFrameSlots; ++i) {
        if (in_frame_ && i == cur_slot_) continue;
        if (slots_[i].fence_armed) return true;
    }
    return false;
}

void Deko3dBackend::release_texture_resources_now(GpuTex& t) noexcept {
    if (t.slab_index >= 0) {
        free_image_slab(t.slab_index, t.slab_offset, t.slab_alloc_size);
        t.slab_index = -1;
        t.slab_offset = 0u;
        t.slab_alloc_size = 0u;
    } else {
#ifdef __SWITCH__
        free_aligned_block(t.mem, t.backing);
#endif
    }
#ifdef __SWITCH__
    if (img_descs_ && t.desc_id >= kDynDescBase && t.desc_id < kMaxDescs) {
        std::memset(&img_descs_[t.desc_id], 0, sizeof(DkImageDescriptor));
        descriptors_dirty_ = true;
    }
#endif
    if (t.desc_id >= kDynDescBase && t.desc_id < kMaxDescs) {
        free_descs_.push_back(t.desc_id);
        t.desc_id = 0u;
    }
}

bool Deko3dBackend::reclaim_retired_slots(bool blocking) {
    bool reclaimed_any = false;
    for (std::uint32_t i = 0u; i < kFrameSlots; ++i) {
        if (in_frame_ && i == cur_slot_) continue;
        FrameSlot& slot = slots_[i];
        if (slot.fence_armed) {
#ifdef __SWITCH__
            const std::int64_t timeout_ns = blocking ? -1 : 0;
            const DkResult res = dkFenceWait(&slot.fence, timeout_ns);
            if (res == DkResult_Success) {
                slot.fence_armed = false;
            } else if (res == DkResult_Timeout) {
                continue;
            } else {
                failed_ = true;
                continue;
            }
#else
            if (!blocking && !slot.host_fence_signaled) continue;
            slot.fence_armed = false;
            slot.host_fence_signaled = false;
#endif
        }
        if (!slot.retired.empty()) {
            drain_retired(slot);
            reclaimed_any = true;
        }
    }
    return reclaimed_any;
}

bool Deko3dBackend::reclaim_unreferenced_deferred_in_frame() {
    if (!in_frame_ || has_other_armed_fence()) return false;
    FrameSlot& s = slots_[cur_slot_];
    if (s.deferred_destroy_handles.empty()) return false;

    bool reclaimed = false;
    std::vector<TextureHandle> kept;
    kept.reserve(s.deferred_destroy_handles.size());
    for (TextureHandle h : s.deferred_destroy_handles) {
        auto it = textures_.find(h);
        if (it == textures_.end()) continue;
        if (it->second.last_gpu_ref_frame >= frame_index_) {
            kept.push_back(h);
            continue;
        }
        GpuTex t = it->second;
        textures_.erase(it);
        if (t.dynamic_lru) {
            dynamic_vram_bytes_ = (dynamic_vram_bytes_ >= t.storage_bytes)
                ? (dynamic_vram_bytes_ - t.storage_bytes)
                : 0u;
            if (t.pending_destroy) {
                pending_destroy_dynamic_vram_bytes_ =
                    (pending_destroy_dynamic_vram_bytes_ >= t.storage_bytes)
                        ? (pending_destroy_dynamic_vram_bytes_ - t.storage_bytes)
                        : 0u;
            }
        }
        std::erase_if(pending_uploads_, [h](const PendingSubUpload& u) { return u.handle == h; });
        release_texture_resources_now(t);
        reclaimed = true;
    }
    s.deferred_destroy_handles = std::move(kept);
    return reclaimed;
}

bool Deko3dBackend::evict_one_lru_victim(bool immediate_if_idle) {
    TextureHandle victim = 0u;
    std::uint64_t oldest_stamp = std::numeric_limits<std::uint64_t>::max();
    for (const auto& [h, t] : textures_) {
        if (!t.dynamic_lru || t.pending_destroy) continue;
        // Never evict a texture already referenced in the active frame!
        if (in_frame_ && t.last_use_stamp >= frame_start_stamp_) continue;
        if (immediate_if_idle && in_frame_ && t.last_gpu_ref_frame >= frame_index_) continue;
        if (t.last_use_stamp < oldest_stamp) {
            oldest_stamp = t.last_use_stamp;
            victim = h;
        }
    }
    if (victim == 0u) return false;
    ++total_lru_evictions_;
    if (immediate_if_idle && in_frame_ && !has_other_armed_fence()) {
        auto it = textures_.find(victim);
        if (it != textures_.end()) {
            GpuTex t = it->second;
            textures_.erase(it);
            if (t.dynamic_lru) {
                dynamic_vram_bytes_ = (dynamic_vram_bytes_ >= t.storage_bytes)
                    ? (dynamic_vram_bytes_ - t.storage_bytes)
                    : 0u;
            }
            std::erase_if(pending_uploads_,
                          [victim](const PendingSubUpload& u) { return u.handle == victim; });
            release_texture_resources_now(t);
            return true;
        }
        return false;
    }
    destroy_texture(victim);
    return true;
}

void Deko3dBackend::pre_evict_descriptor_headroom() {
    const std::size_t target_headroom = descriptor_frame_headroom();
    if (free_descs_.size() >= target_headroom) return;

    // 1. Drain any other frame slot whose GPU fence already signaled (non-blocking).
    reclaim_retired_slots(/*blocking=*/false);
    if (free_descs_.size() >= target_headroom) return;

    // 2. Proactively evict oldest LRU textures BEFORE in_frame_ = true so retired descriptors
    //    return cleanly without causing same-frame descriptor exhaustion.
    while (free_descs_.size() + count_pending_reclaim_descs() < target_headroom) {
        if (!evict_one_lru_victim(/*immediate_if_idle=*/false)) break;
    }

    // 3. If immediate free_descs_ is still below urgent headroom (after a large prior-frame burst)
    //    and retired descriptors are waiting on a prior frame's fence, wait now before entering
    //    in_frame_ = true so render_frame() starts with healthy immediate headroom.
    const std::size_t urgent_headroom = std::max<std::size_t>(
        std::min<std::size_t>(target_headroom, kDescriptorPressureThreshold),
        target_headroom / 2u);
    if (free_descs_.size() < urgent_headroom && count_pending_reclaim_descs() > 0u) {
        reclaim_retired_slots(/*blocking=*/true);
        while (free_descs_.size() < target_headroom) {
            if (!evict_one_lru_victim(/*immediate_if_idle=*/false)) break;
        }
    }
}

bool Deko3dBackend::ensure_descriptor_available() {
    if (!free_descs_.empty()) return true;

    // 1. Non-blocking reclaim of any already-signaled retired slots.
    reclaim_retired_slots(/*blocking=*/false);
    if (!free_descs_.empty()) return true;

    if (!in_frame_) {
        wait_idle();
        return !free_descs_.empty();
    }

    // 2. Mid-frame safety net: wait for any prior submitted frame's fence to finish so its
    //    retired descriptors return safely without touching the active frame's draw list.
    reclaim_retired_slots(/*blocking=*/true);
    if (!free_descs_.empty()) return true;

    // 3. No prior GPU frame is in flight now; any deferred-destroy or stale dynamic_lru texture
    //    that has zero GPU references in the current frame (`last_gpu_ref_frame < frame_index_`)
    //    can be reclaimed immediately.
    reclaim_unreferenced_deferred_in_frame();
    if (!free_descs_.empty()) return true;

    if (evict_one_lru_victim(/*immediate_if_idle=*/true)) {
        return !free_descs_.empty();
    }
    return false;
}

void Deko3dBackend::evict_lru_if_needed(std::size_t incoming_bytes) {
    if (free_descs_.size() <= kDescriptorPressureThreshold) {
        reclaim_retired_slots(/*blocking=*/false);
    }
    auto need_vram_evict = [&]() noexcept -> bool {
        const std::size_t live_dynamic_vram =
            (dynamic_vram_bytes_ >= pending_destroy_dynamic_vram_bytes_)
                ? (dynamic_vram_bytes_ - pending_destroy_dynamic_vram_bytes_)
                : 0u;
        return incoming_bytes > 0u &&
               (live_dynamic_vram + incoming_bytes > vram_cap_bytes_);
    };
    auto need_desc_evict = [&]() noexcept -> bool {
        const std::size_t projected_free = free_descs_.size() + count_pending_reclaim_descs();
        return free_descs_.size() <= kDescriptorPressureThreshold &&
               projected_free <= kDescriptorPressureThreshold;
    };

    while (need_vram_evict() || need_desc_evict()) {
        if (!evict_one_lru_victim(/*immediate_if_idle=*/false)) break;
    }
}

bool Deko3dBackend::init(const std::string& shaders_dir, int init_phys_w, int init_phys_h,
                         bool full_ram_mode, std::string& out_error) {
    shutdown();
    out_error.clear();

    full_ram_mode_ = full_ram_mode;
    sampler_draws_[0] = 0u;
    sampler_draws_[1] = 0u;
    for (std::uint64_t& cnt : mv_blend_draws_) cnt = 0u;
    mv_tone_draws_ = 0u;
    mv_clipped_draws_ = 0u;
    mv_clear_rect_draws_ = 0u;
    mv_premul_draws_ = 0u;
    rt_noclear_rebinds_ = 0u;
    mv_batched_quad_merges_ = 0u;
    skipped_unready_draws_ = 0u;
    direct_subrect_uploads_ = 0u;
    direct_create_uploads_ = 0u;
    coalesced_upload_barriers_ = 0u;
    same_frame_copy_barriers_ = 0u;
    image_slab_allocations_ = 0u;
    small_slab_allocations_ = 0u;
    large_slab_allocations_ = 0u;
    committed_slab_bytes_ = 0u;
    frame_upload_count_ = 0u;
    frame_upload_bytes_ = 0u;
    last_vsync_wait_us_ = 0u;
    dyn_capacity_ = full_ram_mode ? kFullDynBytes : kAppletDynBytes;
    vram_cap_bytes_ = full_ram_mode ? kFullDynamicVramCapBytes : kAppletDynamicVramCapBytes;
    render_w_ = static_cast<std::uint32_t>(std::clamp(init_phys_w, 1, static_cast<int>(kMaxSwapW)));
    render_h_ = static_cast<std::uint32_t>(std::clamp(init_phys_h, 1, static_cast<int>(kMaxSwapH)));
    active_scene_log_w_ = kCanvasW;
    active_scene_log_h_ = kCanvasH;
    compute_canvas_physical(active_scene_log_w_, active_scene_log_h_, render_w_, render_h_,
                            active_scene_phys_w_, active_scene_phys_h_);
    failed_ = false;
    in_frame_ = false;
    descriptors_dirty_ = false;
    uploads_need_barrier_ = false;
    cur_slot_ = 0u;
    acquired_img_ = -1;
    next_handle_ = 1u;
    lru_clock_ = 1u;
    frame_start_stamp_ = 1u;
    frame_index_ = 0u;
    dynamic_vram_bytes_ = 0u;
    pending_destroy_dynamic_vram_bytes_ = 0u;
    total_uploaded_chunks_ = 0u;
    total_uploaded_bytes_ = 0u;
    total_lru_evictions_ = 0u;
    missing_texture_draw_count_ = 0u;
    mid_frame_flushed_uploads_ = 0u;
    max_upload_chunk_rows_ = 0u;

    for (FrameSlot& f : slots_) {
        f.owner = this;
        f.dyn_cursor = 0u;
        f.fence_armed = false;
#ifndef __SWITCH__
        f.host_fence_signaled = false;
#endif
        f.deferred_destroy_handles.clear();
        f.retired.clear();
    }

    max_dyn_descs_ = kMaxDescs - kDynDescBase;
    free_descs_.clear();
    free_descs_.reserve(max_dyn_descs_);
    for (std::uint32_t id = kMaxDescs - 1u; id >= kDynDescBase; --id) {
        free_descs_.push_back(id);
    }

#ifdef __SWITCH__
    DkDeviceMaker dm{};
    dkDeviceMakerDefaults(&dm);
    dm.userData = this;
    dm.cbDebug = &Deko3dBackend::dk_debug_cb;
    device_ = dkDeviceCreate(&dm);
    if (!device_) {
        out_error = "dkDeviceCreate failed";
        shutdown();
        return false;
    }

    DkQueueMaker qm{};
    dkQueueMakerDefaults(&qm, device_);
    qm.flags = DkQueueFlags_Graphics;
    queue_ = dkQueueCreate(&qm);
    if (!queue_) {
        out_error = "dkQueueCreate failed";
        shutdown();
        return false;
    }

    DkImageLayoutMaker sm{};
    dkImageLayoutMakerDefaults(&sm, device_);
    sm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent |
               DkImageFlags_Usage2DEngine | DkImageFlags_HwCompression;
    sm.format = DkImageFormat_RGBA8_Unorm;
    sm.dimensions[0] = kMaxSwapW;
    sm.dimensions[1] = kMaxSwapH;
    DkImageLayout slayout{};
    dkImageLayoutInitialize(&slayout, &sm);
    const std::uint32_t s_stride = align_up(
        static_cast<std::uint32_t>(dkImageLayoutGetSize(&slayout)),
        static_cast<std::uint32_t>(dkImageLayoutGetAlignment(&slayout)));

    swap_mem_ = alloc_aligned_block(s_stride * kSwapSlots,
                                    DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image,
                                    swap_backing_);
    if (!swap_mem_) {
        out_error = "swapchain memory alloc failed";
        shutdown();
        return false;
    }

    const DkImage* sc_ptrs[kSwapSlots]{};
    for (std::uint32_t i = 0u; i < kSwapSlots; ++i) {
        dkImageInitialize(&swap_images_[i], &slayout, swap_mem_, i * s_stride);
        sc_ptrs[i] = &swap_images_[i];
    }

    DkSwapchainMaker scm{};
    dkSwapchainMakerDefaults(&scm, device_, nwindowGetDefault(), sc_ptrs, kSwapSlots);
    swapchain_ = dkSwapchainCreate(&scm);
    if (!swapchain_) {
        out_error = "dkSwapchainCreate failed";
        shutdown();
        return false;
    }
    dkSwapchainSetCrop(swapchain_, 0, 0,
                       static_cast<std::int32_t>(render_w_),
                       static_cast<std::int32_t>(render_h_));
    dkSwapchainSetSwapInterval(swapchain_, 1u);

    desc_mem_ = alloc_aligned_block(kMaxDescs * sizeof(DkImageDescriptor),
                                    kCpuWrittenMemFlags,
                                    desc_backing_);
    samp_mem_ = alloc_aligned_block(kSamplerSlotCount * sizeof(DkSamplerDescriptor),
                                    kCpuWrittenMemFlags,
                                    samp_backing_);
    if (!desc_mem_ || !samp_mem_) {
        out_error = "descriptor memory alloc failed";
        shutdown();
        return false;
    }
    img_descs_ = static_cast<DkImageDescriptor*>(dkMemBlockGetCpuAddr(desc_mem_));
    std::memset(img_descs_, 0, kMaxDescs * sizeof(DkImageDescriptor));

    auto* sdescs = static_cast<DkSamplerDescriptor*>(dkMemBlockGetCpuAddr(samp_mem_));
    std::memset(sdescs, 0, kSamplerSlotCount * sizeof(DkSamplerDescriptor));
    {
        // Slot 0 = Linear (CG / standing art / Picture / UI), Slot 1 = Nearest (tilemap / chara chips)
        DkSampler linear{};
        dkSamplerDefaults(&linear);
        linear.minFilter = DkFilter_Linear;
        linear.magFilter = DkFilter_Linear;
        linear.mipFilter = DkMipFilter_None;
        linear.wrapMode[0] = linear.wrapMode[1] = linear.wrapMode[2] = DkWrapMode_ClampToEdge;
        dkSamplerDescriptorInitialize(&sdescs[sampler_slot(SamplerFilter::Linear)], &linear);

        DkSampler nearest = linear;
        nearest.minFilter = DkFilter_Nearest;
        nearest.magFilter = DkFilter_Nearest;
        dkSamplerDescriptorInitialize(&sdescs[sampler_slot(SamplerFilter::Nearest)], &nearest);
    }

    for (std::uint32_t i = 0u; i < kFrameSlots; ++i) {
        FrameSlot& f = slots_[i];
        f.owner = this;
        f.cmd_overflow.reserve(8u);
        f.cmd_mem = alloc_aligned_block(kCmdBytes,
                                        kCpuWrittenMemFlags,
                                        f.cmd_backing);
        f.dyn_mem = alloc_aligned_block(dyn_capacity_,
                                        kCpuWrittenMemFlags,
                                        f.dyn_backing);
        DkCmdBufMaker cm{};
        dkCmdBufMakerDefaults(&cm, device_);
        cm.userData = &f;
        cm.cbAddMem = &Deko3dBackend::cmdbuf_add_mem_cb;
        f.cmd = dkCmdBufCreate(&cm);
        if (!f.cmd_mem || !f.dyn_mem || !f.cmd) {
            out_error = "frame slot memory alloc failed";
            shutdown();
            return false;
        }
        dkCmdBufAddMemory(f.cmd, f.cmd_mem, 0u, kCmdBytes);
        f.dyn_cpu = static_cast<std::uint8_t*>(dkMemBlockGetCpuAddr(f.dyn_mem));
        f.dyn_gpu = dkMemBlockGetGpuAddr(f.dyn_mem);
    }

    std::array<std::vector<std::uint8_t>, kShCount> sh_data{};
    std::array<std::uint32_t, kShCount> sh_off{};
    std::uint32_t total_code = 0u;
    for (std::size_t i = 0u; i < kShCount; ++i) {
        const std::string p = shaders_dir + "/" + kShaderNames[i];
        if (!load_binary_file(p, sh_data[i])) {
            out_error = "missing dksh binary: " + p;
            shutdown();
            return false;
        }
        sh_off[i] = total_code;
        total_code = align_up(total_code + static_cast<std::uint32_t>(sh_data[i].size()),
                              DK_SHADER_CODE_ALIGNMENT);
    }

    code_mem_ = alloc_aligned_block(total_code + DK_SHADER_CODE_UNUSABLE_SIZE,
                                    DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached |
                                    DkMemBlockFlags_Code,
                                    code_backing_);
    if (!code_mem_) {
        out_error = "shader code memblock alloc failed";
        shutdown();
        return false;
    }

    auto* code_ptr = static_cast<std::uint8_t*>(dkMemBlockGetCpuAddr(code_mem_));
    for (std::size_t i = 0u; i < kShCount; ++i) {
        std::memcpy(code_ptr + sh_off[i], sh_data[i].data(), sh_data[i].size());
        DkShaderMaker shm{};
        dkShaderMakerDefaults(&shm, code_mem_, sh_off[i]);
        dkShaderInitialize(&shaders_[i], &shm);
        if (!dkShaderIsValid(&shaders_[i])) {
            out_error = std::string("invalid dksh binary: ") + kShaderNames[i];
            shutdown();
            return false;
        }
    }

    // Always allocate the primary 1920x1080 game canvas (~7.9 MiB) so the 745x400 MV logical
    // canvas renders at its aspect-fit physical resolution in both Applet and Full-RAM NSP mode.
    if (!alloc_offscreen(scene_cur_, kSceneMaxW, kSceneMaxH, kDescSceneCur)) {
        out_error = "offscreen game canvas target alloc failed";
        shutdown();
        return false;
    }

    {
        DkImageLayoutMaker lm{};
        dkImageLayoutMakerDefaults(&lm, device_);
        lm.flags = 0u;
        if (needs_one_gob_tile_fix(1)) {
            lm.flags |= DkImageFlags_CustomTileSize;
            lm.tileSize = DkTileSize_OneGob;
        }
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = 1u;
        lm.dimensions[1] = 1u;
        DkImageLayout lay{};
        dkImageLayoutInitialize(&lay, &lm);
        white_tex_.w = 1;
        white_tex_.h = 1;
        white_tex_.fmt = TextureFormat::RGBA8;
        white_tex_.one_gob_tile = needs_one_gob_tile_fix(1);
        white_tex_.desc_id = kDescWhite;
        white_tex_.storage_bytes = align_up(static_cast<std::uint32_t>(dkImageLayoutGetSize(&lay)),
                                            DK_MEMBLOCK_ALIGNMENT);
        white_tex_.mem = alloc_aligned_block(white_tex_.storage_bytes,
                                             DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image,
                                             white_tex_.backing);
        if (!white_tex_.mem) {
            out_error = "white texture alloc failed";
            shutdown();
            return false;
        }
        dkImageInitialize(&white_tex_.image, &lay, white_tex_.mem, 0u);
        write_image_descriptor(kDescWhite, white_tex_.image, TextureFormat::RGBA8);

        FrameSlot& s0 = slots_[0];
        s0.dyn_cursor = 0u;
        dkCmdBufClear(s0.cmd);
        dkCmdBufAddMemory(s0.cmd, s0.cmd_mem, 0u, kCmdBytes);

        const std::uint8_t white_px[4] = {255u, 255u, 255u, 255u};
        const DkGpuAddr stg_addr = push_dyn_data(s0, white_px, 4u, 64u);
        DkImageView wv{};
        dkImageViewDefaults(&wv, &white_tex_.image);
        const DkCopyBuf cbuf{stg_addr, 0u, 0u};
        const DkImageRect crect{0u, 0u, 0u, 1u, 1u, 1u};
        dkCmdBufCopyBufferToImage(s0.cmd, &cbuf, &wv, &crect, 0u);

        auto clear_rt = [&](const OffscreenTarget& rt, float r, float g, float b) {
            if (!rt.mem) return;
            DkImageView rv{};
            dkImageViewDefaults(&rv, &rt.image);
            dkCmdBufBindRenderTarget(s0.cmd, &rv, nullptr);
            const DkScissor sc{0u, 0u, rt.w, rt.h};
            dkCmdBufSetScissors(s0.cmd, 0u, &sc, 1u);
            dkCmdBufClearColorFloat(s0.cmd, 0u, DkColorMask_RGBA, r, g, b, 1.0f);
        };
        clear_rt(scene_cur_, 0.0f, 0.0f, 0.0f);

        dkCmdBufBarrier(s0.cmd, DkBarrier_Full, kUploadBarrierFlags);
        dkQueueSubmitCommands(queue_, dkCmdBufFinishList(s0.cmd));
        dkQueueFlush(queue_);
        dkQueueWaitIdle(queue_);
    }

    if (failed_ || dkQueueIsInErrorState(queue_)) {
        out_error = "Deko3D queue entered error state during init";
        shutdown();
        return false;
    }
#else
    (void)shaders_dir;
#endif

    initialized_ = true;
    return true;
}

void Deko3dBackend::wait_idle() {
#ifdef __SWITCH__
    if (queue_ && !failed_ && !dkQueueIsInErrorState(queue_)) {
        dkQueueFlush(queue_);
        dkQueueWaitIdle(queue_);
    }
#endif
    for (FrameSlot& f : slots_) {
        f.fence_armed = false;
#ifndef __SWITCH__
        f.host_fence_signaled = false;
#endif
        finalize_deferred_destroys(f);
        drain_retired(f);
    }
}

void Deko3dBackend::shutdown() {
#ifdef __SWITCH__
    if (queue_ && !dkQueueIsInErrorState(queue_)) {
        dkQueueFlush(queue_);
        dkQueueWaitIdle(queue_);
    }
#endif
    pending_uploads_.clear();
    vertices_.clear();
    indices_.clear();
    draw_cmds_.clear();
    mv_quads_.clear();

    for (FrameSlot& f : slots_) {
        f.deferred_destroy_handles.clear();
        drain_retired(f);
        f.dyn_cursor = 0u;
        f.fence_armed = false;
#ifndef __SWITCH__
        f.host_fence_signaled = false;
#endif
#ifdef __SWITCH__
        if (f.cmd) {
            dkCmdBufDestroy(f.cmd);
            f.cmd = nullptr;
        }
        release_cmd_overflow(f);
        free_aligned_block(f.cmd_mem, f.cmd_backing);
        free_aligned_block(f.dyn_mem, f.dyn_backing);
        f.dyn_cpu = nullptr;
        f.dyn_gpu = 0u;
#endif
    }

    for (auto& [h, t] : textures_) {
        (void)h;
        if (t.slab_index < 0) {
#ifdef __SWITCH__
            free_aligned_block(t.mem, t.backing);
#endif
        }
    }
    textures_.clear();
    destroy_all_image_slabs();
    dynamic_vram_bytes_ = 0u;
    pending_destroy_dynamic_vram_bytes_ = 0u;
    free_descs_.clear();
    uploads_need_barrier_ = false;

#ifdef __SWITCH__
    free_aligned_block(white_tex_.mem, white_tex_.backing);
    free_aligned_block(scene_cur_.mem, scene_cur_.backing);
    free_aligned_block(code_mem_, code_backing_);
    free_aligned_block(desc_mem_, desc_backing_);
    img_descs_ = nullptr;
    free_aligned_block(samp_mem_, samp_backing_);

    if (swapchain_) {
        dkSwapchainDestroy(swapchain_);
        swapchain_ = nullptr;
    }
    free_aligned_block(swap_mem_, swap_backing_);

    if (queue_) {
        dkQueueDestroy(queue_);
        queue_ = nullptr;
    }
    if (device_) {
        dkDeviceDestroy(device_);
        device_ = nullptr;
    }
#endif

    in_frame_ = false;
    acquired_img_ = -1;
    initialized_ = false;
}

void Deko3dBackend::set_display_crop(int phys_w, int phys_h) {
    const std::uint32_t nw = static_cast<std::uint32_t>(std::clamp(phys_w, 1, static_cast<int>(kMaxSwapW)));
    const std::uint32_t nh = static_cast<std::uint32_t>(std::clamp(phys_h, 1, static_cast<int>(kMaxSwapH)));
    if (nw == render_w_ && nh == render_h_) return;
    render_w_ = nw;
    render_h_ = nh;
#ifdef __SWITCH__
    if (swapchain_) {
        dkSwapchainSetCrop(swapchain_, 0, 0,
                           static_cast<std::int32_t>(render_w_),
                           static_cast<std::int32_t>(render_h_));
    }
#endif
}

TextureHandle Deko3dBackend::create_texture(int w, int h, TextureFormat fmt,
                                            const void* initial_pixels, bool dynamic_lru,
                                            bool allow_direct_upload) {
    if (!initialized_ || failed_ || w <= 0 || h <= 0 ||
        static_cast<std::uint32_t>(w) > kMaxTextureDim ||
        static_cast<std::uint32_t>(h) > kMaxTextureDim) {
        return 0u;
    }

    const std::uint32_t bpp = format_bpp(fmt);
    const std::uint64_t raw_bytes =
        static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h) * bpp;
    if (raw_bytes == 0u || raw_bytes > 256ULL * 1024ULL * 1024ULL) {
        return 0u;
    }

#ifdef __SWITCH__
    if (!device_) return 0u;
    DkImageLayoutMaker lm{};
    dkImageLayoutMakerDefaults(&lm, device_);
    lm.flags = 0u; // Never set HwCompression on CopyBufferToImage targets
    if (needs_one_gob_tile_fix(h)) {
        lm.flags |= DkImageFlags_CustomTileSize;
        lm.tileSize = DkTileSize_OneGob;
    }
    lm.format = (fmt == TextureFormat::R8) ? DkImageFormat_R8_Unorm : DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = static_cast<std::uint32_t>(w);
    lm.dimensions[1] = static_cast<std::uint32_t>(h);
    DkImageLayout layout{};
    dkImageLayoutInitialize(&layout, &lm);
    const std::uint32_t layout_align = std::max<std::uint32_t>(
        512u, static_cast<std::uint32_t>(dkImageLayoutGetAlignment(&layout)));
    const std::uint32_t layout_sz = std::max<std::uint32_t>(
        4096u, static_cast<std::uint32_t>(dkImageLayoutGetSize(&layout)));
    const std::uint32_t est_storage_sz = align_up(layout_sz, std::max<std::uint32_t>(layout_align, 4096u));
#else
    const std::uint32_t layout_align = 4096u;
    const std::uint32_t layout_sz = align_up(
        std::max(4096u, static_cast<std::uint32_t>(raw_bytes)), 4096u);
    const std::uint32_t est_storage_sz = layout_sz;
#endif

    // Trigger LRU eviction on EITHER VRAM cap (320 MiB Full-RAM / 64 MiB Applet) OR descriptors
    evict_lru_if_needed(dynamic_lru ? static_cast<std::size_t>(est_storage_sz) : 0u);
    if (!ensure_descriptor_available()) {
        return 0u;
    }

    GpuTex t{};
    t.w = w;
    t.h = h;
    t.fmt = fmt;
    t.dynamic_lru = dynamic_lru;
    t.one_gob_tile = needs_one_gob_tile_fix(h);
    t.pending_destroy = false;
    t.host_uploaded = false;
    t.gpu_ready = false;
    t.last_use_stamp = ++lru_clock_;

    // Sub-allocate from pooled GPU image slabs to eliminate per-texture Horizon NVDRV
    // dkMemBlockCreate/Destroy ioctl stalls (0.5-2.0 ms each). Oversized textures (> slab/2)
    // transparently fall back to dedicated DkMemBlock allocations.
    int slab_idx = -1;
    std::uint32_t slab_off = 0u;
    std::uint32_t slab_sz = 0u;
    if (alloc_image_slab(layout_sz, layout_align, slab_idx, slab_off, slab_sz)) {
        t.slab_index = slab_idx;
        t.slab_offset = slab_off;
        t.slab_alloc_size = slab_sz;
        t.storage_bytes = slab_sz;
#ifdef __SWITCH__
        const std::uint32_t desc = free_descs_.back();
        free_descs_.pop_back();
        t.desc_id = desc;
        dkImageInitialize(&t.image, &layout, image_slabs_[static_cast<std::size_t>(slab_idx)].mem,
                          slab_off);
        write_image_descriptor(desc, t.image, fmt);
#else
        const std::uint32_t desc = free_descs_.back();
        free_descs_.pop_back();
        t.desc_id = desc;
#endif
    } else {
        t.storage_bytes = est_storage_sz;
#ifdef __SWITCH__
        t.mem = alloc_aligned_block(est_storage_sz,
                                    DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, t.backing);
        if (!t.mem) return 0u;
        const std::uint32_t desc = free_descs_.back();
        free_descs_.pop_back();
        t.desc_id = desc;
        dkImageInitialize(&t.image, &layout, t.mem, 0u);
        write_image_descriptor(desc, t.image, fmt);
#else
        const std::uint32_t desc = free_descs_.back();
        free_descs_.pop_back();
        t.desc_id = desc;
#endif
    }

    TextureHandle hnd = 0u;
    do {
        hnd = next_handle_++;
        if (hnd == 0u) hnd = next_handle_++;
    } while (textures_.find(hnd) != textures_.end());

    // Zero-copy direct in-frame staging when opted-in (MvDeko3dRenderer): avoids PendingSubUpload
    // heap allocation + double memcpy when the texture fits within remaining staging budget.
    // Tall textures exceeding adaptive_rows (e.g. firework.png 960x2688 = 9.84 MiB in Full-RAM
    // 24 MiB staging) emit a loop of <= adaptive_rows (<= kMaxUploadChunkRows) CopyBufferToImage
    // chunks in Frame 0 and become gpu_ready immediately. Oversized textures exceeding remaining
    // staging (e.g. Parallax_01c 24.7 MiB or Applet 4 MiB) stay on the deferred chunked path.
    if (allow_direct_upload && in_frame_ && initial_pixels != nullptr) {
        const std::uint32_t mesh_res = mesh_reserve_bytes();
        const std::uint32_t usable_limit =
            (dyn_capacity_ > mesh_res) ? (dyn_capacity_ - mesh_res) : 0u;
        const std::size_t row_bytes = static_cast<std::size_t>(w) * bpp;
        const std::uint32_t adaptive_rows = compute_adaptive_chunk_rows(usable_limit, row_bytes);
        FrameSlot& slot = slots_[cur_slot_];
        std::uint64_t simulated_cur = slot.dyn_cursor;
        for (int y_off = 0; y_off < h; ) {
            const int chunk_rows = std::min(h - y_off, static_cast<int>(adaptive_rows));
            const std::uint64_t chunk_bytes =
                static_cast<std::uint64_t>(chunk_rows) * static_cast<std::uint64_t>(row_bytes);
            simulated_cur = (simulated_cur + 63ULL) & ~63ULL;
            simulated_cur += chunk_bytes;
            y_off += chunk_rows;
        }
        if (simulated_cur <= usable_limit) {
            const auto* src_base = static_cast<const std::uint8_t*>(initial_pixels);
            for (int y_off = 0; y_off < h; ) {
                const int chunk_rows = std::min(h - y_off, static_cast<int>(adaptive_rows));
                const std::uint32_t chunk_bytes = static_cast<std::uint32_t>(
                    static_cast<std::size_t>(chunk_rows) * row_bytes);
                const std::uint32_t chunk_cur = align_up(slot.dyn_cursor, 64u);
                if (t.last_copy_frame == frame_index_) {
#ifdef __SWITCH__
                    dkCmdBufBarrier(slot.cmd, DkBarrier_Full, kSameFrameCopyBarrierFlags);
#endif
                    ++same_frame_copy_barriers_;
                }
#ifdef __SWITCH__
                std::memcpy(slot.dyn_cpu + chunk_cur,
                            src_base + static_cast<std::size_t>(y_off) * row_bytes,
                            chunk_bytes);
                slot.dyn_cursor = chunk_cur + chunk_bytes;
                const DkGpuAddr stg = slot.dyn_gpu + chunk_cur;
                DkImageView view{};
                dkImageViewDefaults(&view, &t.image);
                const DkCopyBuf src_buf{stg, 0u, 0u};
                const DkImageRect dst_r{
                    0u,
                    static_cast<std::uint32_t>(y_off),
                    0u,
                    static_cast<std::uint32_t>(w),
                    static_cast<std::uint32_t>(chunk_rows),
                    1u,
                };
                dkCmdBufCopyBufferToImage(slot.cmd, &src_buf, &view, &dst_r, 0u);
#else
                (void)src_base;
                slot.dyn_cursor = chunk_cur + chunk_bytes;
#endif
                t.last_copy_frame = frame_index_;
                max_upload_chunk_rows_ =
                    std::max(max_upload_chunk_rows_, static_cast<std::uint32_t>(chunk_rows));
                ++total_uploaded_chunks_;
                total_uploaded_bytes_ += chunk_bytes;
                ++frame_upload_count_;
                frame_upload_bytes_ += chunk_bytes;
                y_off += chunk_rows;
            }
            uploads_need_barrier_ = true;
            t.host_uploaded = true;
            t.gpu_ready = true;
            t.last_gpu_ref_frame = frame_index_;
            textures_.emplace(hnd, t);
            if (dynamic_lru) {
                dynamic_vram_bytes_ += t.storage_bytes;
            }
            ++direct_create_uploads_;
            ++mid_frame_flushed_uploads_;
            return hnd;
        }
    }

    textures_.emplace(hnd, t);
    if (dynamic_lru) {
        dynamic_vram_bytes_ += t.storage_bytes;
    }

    PendingSubUpload up{};
    up.handle = hnd;
    up.x = 0;
    up.y = 0;
    up.w = w;
    up.h = h;
    up.uploaded_rows = 0;
    up.bpp = bpp;
    if (initial_pixels != nullptr) {
        up.zero_fill = false;
        up.bytes.resize(static_cast<std::size_t>(raw_bytes));
        std::memcpy(up.bytes.data(), initial_pixels, static_cast<std::size_t>(raw_bytes));
    } else {
        // Avoid heap-allocating megabytes of zeros for empty FontAtlas / streaming pages
        up.zero_fill = true;
    }
    pending_uploads_.push_back(std::move(up));
    return hnd;
}

TextureHandle Deko3dBackend::create_render_target(int w, int h, bool dynamic_lru) {
    if (!initialized_ || failed_ || w <= 0 || h <= 0 ||
        static_cast<std::uint32_t>(w) > kMaxTextureDim ||
        static_cast<std::uint32_t>(h) > kMaxTextureDim) {
        return 0u;
    }

    const std::uint64_t raw_bytes =
        static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h) * 4u;
    if (raw_bytes == 0u || raw_bytes > 256ULL * 1024ULL * 1024ULL) {
        return 0u;
    }

#ifdef __SWITCH__
    if (!device_) return 0u;
    DkImageLayoutMaker lm{};
    dkImageLayoutMakerDefaults(&lm, device_);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    if (needs_one_gob_tile_fix(static_cast<int>(h))) {
        lm.flags |= DkImageFlags_CustomTileSize;
        lm.tileSize = DkTileSize_OneGob;
    } else {
        lm.flags |= DkImageFlags_HwCompression;
    }
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = static_cast<std::uint32_t>(w);
    lm.dimensions[1] = static_cast<std::uint32_t>(h);
    DkImageLayout layout{};
    dkImageLayoutInitialize(&layout, &lm);
    const std::uint32_t storage_sz = align_up(
        std::max(4096u, static_cast<std::uint32_t>(dkImageLayoutGetSize(&layout))),
        DK_MEMBLOCK_ALIGNMENT);
#else
    const std::uint32_t storage_sz = align_up(
        std::max(4096u, static_cast<std::uint32_t>(raw_bytes)), 4096u);
#endif

    evict_lru_if_needed(dynamic_lru ? static_cast<std::size_t>(storage_sz) : 0u);
    if (!ensure_descriptor_available()) {
        return 0u;
    }

    GpuTex t{};
    t.w = w;
    t.h = h;
    t.fmt = TextureFormat::RGBA8;
    t.storage_bytes = storage_sz;
    t.dynamic_lru = dynamic_lru;
    t.is_render_target = true;
    t.one_gob_tile = needs_one_gob_tile_fix(h);
    t.pending_destroy = false;
    t.host_uploaded = true;
    t.gpu_ready = true;
    t.last_use_stamp = ++lru_clock_;

#ifdef __SWITCH__
    t.mem = alloc_aligned_block(storage_sz, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, t.backing);
    if (!t.mem) return 0u;
    const std::uint32_t desc = free_descs_.back();
    free_descs_.pop_back();
    t.desc_id = desc;
    dkImageInitialize(&t.image, &layout, t.mem, 0u);
    write_image_descriptor(desc, t.image, TextureFormat::RGBA8);
#else
    const std::uint32_t desc = free_descs_.back();
    free_descs_.pop_back();
    t.desc_id = desc;
#endif

    TextureHandle hnd = 0u;
    do {
        hnd = next_handle_++;
        if (hnd == 0u) hnd = next_handle_++;
    } while (textures_.find(hnd) != textures_.end());

    textures_.emplace(hnd, t);
    if (dynamic_lru) {
        dynamic_vram_bytes_ += storage_sz;
    }
    return hnd;
}

void Deko3dBackend::update_texture_subrect_strided(TextureHandle h, int x, int y, int w, int h_px,
                                                   const void* src_top_left,
                                                   std::size_t src_stride_bytes) {
    if (!initialized_ || failed_ || h == 0u || !src_top_left || w <= 0 || h_px <= 0) return;
    auto it = textures_.find(h);
    if (it == textures_.end() || it->second.pending_destroy) return;
    GpuTex& t = it->second;
    if (x < 0 || y < 0 || x + w > t.w || y + h_px > t.h) return;

    const std::uint32_t bpp = format_bpp(t.fmt);
    const std::size_t row_bytes = static_cast<std::size_t>(w) * bpp;
    if (src_stride_bytes < row_bytes) return;
    const std::size_t byte_len = row_bytes * static_cast<std::size_t>(h_px);

    t.last_use_stamp = ++lru_clock_;

    // Fast path: when in_frame_, rows <= adaptive_max_rows, no earlier queued upload exists
    // for this handle (strict FIFO), and staging headroom (preserving mesh_reserve_bytes()) fits
    // byte_len, memcpy directly into the active FrameSlot staging ring (0 heap alloc, 1 copy).
    const std::uint32_t mesh_res = mesh_reserve_bytes();
    const std::uint32_t direct_usable_limit =
        (dyn_capacity_ > mesh_res) ? (dyn_capacity_ - mesh_res) : 0u;
    const std::uint32_t direct_adaptive_rows =
        compute_adaptive_chunk_rows(direct_usable_limit, row_bytes);
    if (in_frame_ && h_px <= static_cast<int>(direct_adaptive_rows)) {
        bool has_pending_for_handle = false;
        for (const PendingSubUpload& u : pending_uploads_) {
            if (u.handle == h) {
                has_pending_for_handle = true;
                break;
            }
        }
        if (!has_pending_for_handle) {
            FrameSlot& slot = slots_[cur_slot_];
            const std::uint32_t usable_limit = direct_usable_limit;
            const std::uint32_t aligned_cur = align_up(slot.dyn_cursor, 64u);
            if (aligned_cur <= usable_limit &&
                byte_len <= static_cast<std::size_t>(usable_limit - aligned_cur)) {
                // Serialize same-frame Write-After-Write CopyBufferToImage targeting the same
                // DkImage (e.g. FontAtlas zero-fill + first glyph subrect, or shared 64B GOB).
                if (t.last_copy_frame == frame_index_) {
#ifdef __SWITCH__
                    dkCmdBufBarrier(slot.cmd, DkBarrier_Full, kSameFrameCopyBarrierFlags);
#endif
                    ++same_frame_copy_barriers_;
                }
#ifdef __SWITCH__
                std::uint8_t* dst = slot.dyn_cpu + aligned_cur;
                const auto* src = static_cast<const std::uint8_t*>(src_top_left);
                if (src_stride_bytes == row_bytes) {
                    std::memcpy(dst, src, byte_len);
                } else {
                    for (int row = 0; row < h_px; ++row) {
                        std::memcpy(dst + static_cast<std::size_t>(row) * row_bytes,
                                    src + static_cast<std::size_t>(row) * src_stride_bytes,
                                    row_bytes);
                    }
                }
                slot.dyn_cursor = aligned_cur + static_cast<std::uint32_t>(byte_len);
                const DkGpuAddr stg = slot.dyn_gpu + aligned_cur;
                DkImageView view{};
                dkImageViewDefaults(&view, &t.image);
                const DkCopyBuf src_buf{stg, 0u, 0u};
                const DkImageRect dst_r{
                    static_cast<std::uint32_t>(x),
                    static_cast<std::uint32_t>(y),
                    0u,
                    static_cast<std::uint32_t>(w),
                    static_cast<std::uint32_t>(h_px),
                    1u,
                };
                dkCmdBufCopyBufferToImage(slot.cmd, &src_buf, &view, &dst_r, 0u);
#else
                slot.dyn_cursor = aligned_cur + static_cast<std::uint32_t>(byte_len);
#endif
                t.last_copy_frame = frame_index_;
                uploads_need_barrier_ = true;
                t.host_uploaded = true;
                t.gpu_ready = true;
                t.last_gpu_ref_frame = frame_index_;
                max_upload_chunk_rows_ =
                    std::max(max_upload_chunk_rows_, static_cast<std::uint32_t>(h_px));
                ++total_uploaded_chunks_;
                total_uploaded_bytes_ += byte_len;
                ++direct_subrect_uploads_;
                ++mid_frame_flushed_uploads_;
                ++frame_upload_count_;
                frame_upload_bytes_ += byte_len;
                return;
            }
        }
    }

    // Queued fallback: single row-packed copy directly into PendingSubUpload::bytes.
    PendingSubUpload up{};
    up.handle = h;
    up.x = x;
    up.y = y;
    up.w = w;
    up.h = h_px;
    up.uploaded_rows = 0;
    up.bpp = bpp;
    up.zero_fill = false;
    up.bytes.resize(byte_len);
    const auto* src = static_cast<const std::uint8_t*>(src_top_left);
    if (src_stride_bytes == row_bytes) {
        std::memcpy(up.bytes.data(), src, byte_len);
    } else {
        for (int row = 0; row < h_px; ++row) {
            std::memcpy(up.bytes.data() + static_cast<std::size_t>(row) * row_bytes,
                        src + static_cast<std::size_t>(row) * src_stride_bytes,
                        row_bytes);
        }
    }
    pending_uploads_.push_back(std::move(up));
}

void Deko3dBackend::update_texture_subrect(TextureHandle h, int x, int y, int w, int h_px,
                                           const void* pixels) {
    auto it = textures_.find(h);
    if (it == textures_.end() || w <= 0) return;
    update_texture_subrect_strided(h, x, y, w, h_px, pixels,
                                   static_cast<std::size_t>(w) * format_bpp(it->second.fmt));
}

void Deko3dBackend::update_texture_full(TextureHandle h, const void* pixels) {
    int w = 0;
    int h_px = 0;
    if (get_texture_size(h, w, h_px)) {
        update_texture_subrect(h, 0, 0, w, h_px, pixels);
    }
}

void Deko3dBackend::touch_texture_lru(TextureHandle h) noexcept {
    auto it = textures_.find(h);
    if (it != textures_.end() && !it->second.pending_destroy) {
        it->second.last_use_stamp = ++lru_clock_;
        if (in_frame_) {
            it->second.last_gpu_ref_frame = frame_index_;
        }
    }
}

void Deko3dBackend::destroy_texture(TextureHandle h) {
    if (h == 0u) return;
    auto it = textures_.find(h);
    if (it == textures_.end()) return;

    // CRITICAL: Never remove a texture handle from textures_ mid-frame while draw_cmds_
    // in the current frame may still reference it! Defer erasure to end_frame() after
    // execute_draw_list(), and then move GPU resources to the DkFence-retired ring.
    if (in_frame_) {
        if (!it->second.pending_destroy) {
            it->second.pending_destroy = true;
            if (it->second.dynamic_lru) {
                pending_destroy_dynamic_vram_bytes_ += it->second.storage_bytes;
            }
            slots_[cur_slot_].deferred_destroy_handles.push_back(h);
        }
        return;
    }

    GpuTex t = it->second;
    textures_.erase(it);
    if (t.dynamic_lru) {
        dynamic_vram_bytes_ = (dynamic_vram_bytes_ >= t.storage_bytes)
            ? (dynamic_vram_bytes_ - t.storage_bytes)
            : 0u;
    }
    std::erase_if(pending_uploads_, [h](const PendingSubUpload& u) { return u.handle == h; });
    retire_texture_entry(std::move(t));
}

bool Deko3dBackend::get_texture_size(TextureHandle h, int& out_w, int& out_h) const noexcept {
    auto it = textures_.find(h);
    if (it == textures_.end() || it->second.pending_destroy) {
        out_w = 0;
        out_h = 0;
        return false;
    }
    out_w = it->second.w;
    out_h = it->second.h;
    return true;
}

bool Deko3dBackend::is_texture_alive(TextureHandle h) const noexcept {
    if (h == 0u) return false;
    auto it = textures_.find(h);
    return it != textures_.end() && !it->second.pending_destroy;
}

bool Deko3dBackend::is_texture_gpu_ready(TextureHandle h) const noexcept {
    if (h == 0u) return false;
    auto it = textures_.find(h);
    return it != textures_.end() && !it->second.pending_destroy && it->second.gpu_ready;
}

bool Deko3dBackend::uses_one_gob_tile_fix(TextureHandle h) const noexcept {
    if (h == 0u) return false;
    auto it = textures_.find(h);
    return it != textures_.end() && !it->second.pending_destroy && it->second.one_gob_tile;
}

std::size_t Deko3dBackend::texture_storage_bytes(TextureHandle h) const noexcept {
    if (h == 0u) return 0u;
    auto it = textures_.find(h);
    return (it != textures_.end()) ? static_cast<std::size_t>(it->second.storage_bytes) : 0u;
}

bool Deko3dBackend::record_pending_uploads(FrameSlot& slot, bool mid_frame_pass) {
    if (pending_uploads_.empty()) return true;

    // Reserve kMidFrameUploadReserveBytes during begin_frame() so end_frame() ALWAYS retains
    // staging headroom for mid-frame FontAtlas glyph uploads even while a >14 MiB CG is chunking.
    const std::uint32_t mesh_res = mesh_reserve_bytes();
    const std::uint32_t reserve_bytes = mid_frame_pass
        ? mesh_res
        : (mesh_res + kMidFrameUploadReserveBytes);
    const std::uint32_t usable_limit =
        (dyn_capacity_ > reserve_bytes) ? (dyn_capacity_ - reserve_bytes) : 0u;
    [[maybe_unused]] bool did_upload = false;

    auto emit_chunk = [&](PendingSubUpload& up, GpuTex& tex,
                          std::uint32_t aligned_cur, int chunk_rows,
                          std::size_t row_bytes) -> bool {
        const std::uint32_t chunk_bytes =
            static_cast<std::uint32_t>(static_cast<std::size_t>(chunk_rows) * row_bytes);
#ifdef __SWITCH__
        (void)aligned_cur;
        const void* src_ptr = up.zero_fill
            ? nullptr
            : (up.bytes.data() + static_cast<std::size_t>(up.uploaded_rows) * row_bytes);
        const DkGpuAddr stg = push_dyn_data(slot, src_ptr, chunk_bytes, 64u, up.zero_fill);
        if (!stg) {
            return false;
        }
        // Serialize same-frame Write-After-Write CopyBufferToImage to the same DkImage
        // (e.g. FontAtlas zero_fill=true + glyph subrect, or multi-chunk GOB-spanning upload).
        if (tex.last_copy_frame == frame_index_) {
            dkCmdBufBarrier(slot.cmd, DkBarrier_Full, kSameFrameCopyBarrierFlags);
            ++same_frame_copy_barriers_;
        }
        DkImageView view{};
        dkImageViewDefaults(&view, &tex.image);
        const DkCopyBuf src{stg, 0u, 0u};
        const DkImageRect dst_r{
            static_cast<std::uint32_t>(up.x),
            static_cast<std::uint32_t>(up.y + up.uploaded_rows),
            0u,
            static_cast<std::uint32_t>(up.w),
            static_cast<std::uint32_t>(chunk_rows),
            1u,
        };
        dkCmdBufCopyBufferToImage(slot.cmd, &src, &view, &dst_r, 0u);
#else
        if (tex.last_copy_frame == frame_index_) {
            ++same_frame_copy_barriers_;
        }
        slot.dyn_cursor = aligned_cur + chunk_bytes;
#endif
        tex.last_copy_frame = frame_index_;
        up.uploaded_rows += chunk_rows;
        tex.last_gpu_ref_frame = frame_index_;
        max_upload_chunk_rows_ = std::max(max_upload_chunk_rows_, static_cast<std::uint32_t>(chunk_rows));
        did_upload = true;
        ++total_uploaded_chunks_;
        total_uploaded_bytes_ += chunk_bytes;
        ++frame_upload_count_;
        frame_upload_bytes_ += chunk_bytes;
        if (mid_frame_pass) {
            ++mid_frame_flushed_uploads_;
        }
        return true;
    };

    auto run_pass = [&](bool complete_only) {
        std::vector<TextureHandle> blocked_handles;
        auto is_blocked = [&](TextureHandle h) noexcept {
            return std::find(blocked_handles.begin(), blocked_handles.end(), h) != blocked_handles.end();
        };
        auto mark_blocked = [&](TextureHandle h) {
            if (!is_blocked(h)) {
                blocked_handles.push_back(h);
            }
        };

        std::size_t idx = 0u;
        while (idx < pending_uploads_.size()) {
            PendingSubUpload& up = pending_uploads_[idx];
            auto it = textures_.find(up.handle);
            if (it == textures_.end()) {
                pending_uploads_.erase(pending_uploads_.begin() + static_cast<std::ptrdiff_t>(idx));
                continue;
            }
            const int rem_rows = up.h - up.uploaded_rows;
            if (rem_rows <= 0 || up.w <= 0) {
                it->second.host_uploaded = true;
                it->second.gpu_ready = true;
                pending_uploads_.erase(pending_uploads_.begin() + static_cast<std::ptrdiff_t>(idx));
                continue;
            }

            // Strictly preserve FIFO ordering for multiple uploads targeting the same TextureHandle!
            if (is_blocked(up.handle)) {
                ++idx;
                continue;
            }

            const std::uint32_t aligned_cur = align_up(slot.dyn_cursor, 64u);
            if (aligned_cur >= usable_limit) {
                break;
            }
            const std::size_t avail_bytes = static_cast<std::size_t>(usable_limit - aligned_cur);
            const std::size_t row_bytes = static_cast<std::size_t>(up.w) * up.bpp;
            const std::size_t rem_bytes = static_cast<std::size_t>(rem_rows) * row_bytes;
            const std::size_t max_rows = avail_bytes / row_bytes;
            const std::uint32_t adaptive_max_rows =
                compute_adaptive_chunk_rows(usable_limit, row_bytes);

            if (complete_only) {
                // Mid-frame priority pass: service complete fitting uploads on unblocked handles
                // (e.g. newly rasterized FontAtlas glyphs) BEFORE letting huge textures consume
                // the reserved mid-frame staging headroom.
                if (rem_bytes > avail_bytes || rem_rows > static_cast<int>(adaptive_max_rows)) {
                    mark_blocked(up.handle);
                    ++idx;
                    continue;
                }
                if (!emit_chunk(up, it->second, aligned_cur, rem_rows, row_bytes)) {
                    mark_blocked(up.handle);
                    ++idx;
                    continue;
                }
                it->second.host_uploaded = true;
                it->second.gpu_ready = true;
                pending_uploads_.erase(pending_uploads_.begin() + static_cast<std::ptrdiff_t>(idx));
                continue;
            }

            if (max_rows == 0u) {
                if (slot.dyn_cursor == 0u) {
                    // Single row exceeds entire staging buffer (impossible for w <= 16384 RGBA8)
                    pending_uploads_.erase(pending_uploads_.begin() + static_cast<std::ptrdiff_t>(idx));
                    continue;
                }
                // Cannot fit a row of this handle in the remaining staging bytes; continue scanning
                // so smaller uploads on OTHER TextureHandles can still make progress this frame.
                mark_blocked(up.handle);
                ++idx;
                continue;
            }

            // Adaptive row-chunk ceiling (staging_budget / (row_bytes * 2), clamped to [1, 2048])
            // keeps wide/tall textures (e.g. 2493x2600 Parallax_01c, 3326x700 Desert2) safe in
            // both Full-RAM (24 MiB) and Applet (4 MiB) staging budgets.
            const int chunk_rows = static_cast<int>(std::min<std::size_t>(
                std::min<std::size_t>(static_cast<std::size_t>(rem_rows), max_rows),
                static_cast<std::size_t>(adaptive_max_rows)));
            if (!emit_chunk(up, it->second, aligned_cur, chunk_rows, row_bytes)) {
                mark_blocked(up.handle);
                ++idx;
                continue;
            }

            if (up.uploaded_rows >= up.h) {
                it->second.host_uploaded = true;
                it->second.gpu_ready = true;
                pending_uploads_.erase(pending_uploads_.begin() + static_cast<std::ptrdiff_t>(idx));
            } else {
                // Partially chunked: leave remaining rows for subsequent frame, but do NOT block
                // independent TextureHandles queued behind it!
                mark_blocked(up.handle);
                ++idx;
            }
        }
    };

    if (mid_frame_pass) {
        // First flush all complete fitting mid-frame uploads (glyphs/UI) using reserved headroom,
        // then opportunistically chunk any remaining uploads with leftover headroom.
        run_pass(/*complete_only=*/true);
    }
    run_pass(/*complete_only=*/false);

    if (did_upload) {
        uploads_need_barrier_ = true;
    }
    return true;
}

bool Deko3dBackend::begin_frame(Color4 clear_col) {
    if (!initialized_ || failed_) return false;

    vertices_.clear();
    indices_.clear();
    draw_cmds_.clear();
    mv_quads_.clear();

    FrameSlot& s = slots_[cur_slot_];
    last_vsync_wait_us_ = 0u;
#ifdef __SWITCH__
    if (!queue_ || !swapchain_ || dkQueueIsInErrorState(queue_)) {
        failed_ = true;
        return false;
    }
    std::uint64_t vsync_ticks = 0u;
    if (s.fence_armed) {
        const std::uint64_t tw0 = armGetSystemTick();
        if (dkFenceWait(&s.fence, -1) != DkResult_Success) {
            failed_ = true;
            return false;
        }
        vsync_ticks += (armGetSystemTick() - tw0);
        s.fence_armed = false;
    }
    drain_retired(s);

    const std::uint64_t ta0 = armGetSystemTick();
    acquired_img_ = dkQueueAcquireImage(queue_, swapchain_);
    vsync_ticks += (armGetSystemTick() - ta0);
    last_vsync_wait_us_ = armTicksToNs(vsync_ticks) / 1000ULL;
    if (acquired_img_ < 0 || acquired_img_ >= static_cast<int>(kSwapSlots)) {
        failed_ = true;
        return false;
    }

    // Pre-evict descriptor headroom BEFORE entering in_frame_ = true so render_frame() starts
    // with a healthy burst margin (and any zeroed descriptors are invalidated right below).
    pre_evict_descriptor_headroom();
    if (failed_) {
        return false;
    }

    s.dyn_cursor = 0u;
    dkCmdBufClear(s.cmd);
    release_cmd_overflow(s);
    dkCmdBufAddMemory(s.cmd, s.cmd_mem, 0u, kCmdBytes);

    DkMultisampleState ms{};
    dkMultisampleStateDefaults(&ms);
    dkCmdBufBindMultisampleState(s.cmd, &ms);
    dkCmdBufBindImageDescriptorSet(s.cmd, dkMemBlockGetGpuAddr(desc_mem_), kMaxDescs);
    dkCmdBufBindSamplerDescriptorSet(s.cmd, dkMemBlockGetGpuAddr(samp_mem_), kSamplerSlotCount);
    dkCmdBufBarrier(s.cmd, DkBarrier_Full, kDescBarrierFlags);
    descriptors_dirty_ = false;
#else
    (void)clear_col;
    if (s.fence_armed) {
        s.fence_armed = false;
        s.host_fence_signaled = false;
    }
    drain_retired(s);
    pre_evict_descriptor_headroom();
    s.dyn_cursor = 0u;
    acquired_img_ = 0;
#endif

    ++frame_index_;
    frame_start_stamp_ = ++lru_clock_;
    frame_upload_count_ = 0u;
    frame_upload_bytes_ = 0u;
    uploads_need_barrier_ = false;
    in_frame_ = true;

    // Drain any queued texture uploads at frame start
    (void)record_pending_uploads(s, /*mid_frame_pass=*/false);

#ifdef __SWITCH__
    DkImageView swv{};
    dkImageViewDefaults(&swv, &swap_images_[acquired_img_]);
    dkCmdBufBindRenderTarget(s.cmd, &swv, nullptr);
    const DkViewport vp{0.0f, 0.0f, static_cast<float>(render_w_), static_cast<float>(render_h_), 0.0f, 1.0f};
    const DkScissor sc{0u, 0u, render_w_, render_h_};
    dkCmdBufSetViewports(s.cmd, 0u, &vp, 1u);
    dkCmdBufSetScissors(s.cmd, 0u, &sc, 1u);

    const auto cf = clear_col.to_float4();
    dkCmdBufClearColorFloat(s.cmd, 0u, DkColorMask_RGBA, cf[0], cf[1], cf[2], cf[3]);
#endif
    return true;
}

void Deko3dBackend::present_game_canvas_plain(RectF dst_screen_rect) {
    if (!in_frame_ || dst_screen_rect.empty()) return;

    // Exact texel-aligned UV span of the active canvas region inside the kSceneMax target.
    const float u_max = std::min(1.0f, static_cast<float>(active_scene_phys_w_) / static_cast<float>(kSceneMaxW));
    const float v_max = std::min(1.0f, static_cast<float>(active_scene_phys_h_) / static_cast<float>(kSceneMaxH));
    // 1:1 texel-to-pixel presentation uses Nearest (bit-exact); any rescale uses Linear.
    const long dst_phys_w = std::lround(dst_screen_rect.w * static_cast<float>(render_w_) / kLogicalW);
    const long dst_phys_h = std::lround(dst_screen_rect.h * static_cast<float>(render_h_) / kLogicalH);
    const bool one_to_one = dst_phys_w == static_cast<long>(active_scene_phys_w_) &&
                            dst_phys_h == static_cast<long>(active_scene_phys_h_);

    const std::uint32_t base_v = static_cast<std::uint32_t>(vertices_.size());
    const std::uint32_t base_i = static_cast<std::uint32_t>(indices_.size());
    const std::uint32_t packed = Color4::rgba(255u, 255u, 255u, 255u).pack_abgr();

    const float x0 = dst_screen_rect.x;
    const float y0 = dst_screen_rect.y;
    const float x1 = dst_screen_rect.x + dst_screen_rect.w;
    const float y1 = dst_screen_rect.y + dst_screen_rect.h;

    vertices_.push_back(Vertex2D{x0, y0, 0.0f,  0.0f,  packed});
    vertices_.push_back(Vertex2D{x1, y0, u_max, 0.0f,  packed});
    vertices_.push_back(Vertex2D{x1, y1, u_max, v_max, packed});
    vertices_.push_back(Vertex2D{x0, y1, 0.0f,  v_max, packed});

    indices_.push_back(base_v + 0u);
    indices_.push_back(base_v + 1u);
    indices_.push_back(base_v + 2u);
    indices_.push_back(base_v + 0u);
    indices_.push_back(base_v + 2u);
    indices_.push_back(base_v + 3u);

    DrawCmd c{};
    c.kind = CmdKind::PresentScenePlain;
    c.tex = 0u; // 0 => internal scene_cur_ (kDescSceneCur)
    c.filter = one_to_one ? SamplerFilter::Nearest : SamplerFilter::Linear;
    c.idx_offset = base_i;
    c.idx_count = 6u;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::begin_render_target(TextureHandle rt, float logical_w, float logical_h,
                                        Color4 clear_col, bool clear) {
    if (!in_frame_ || rt == 0u) return;
    int rw = 0;
    int rh = 0;
    if (!get_texture_size(rt, rw, rh) || rw <= 0 || rh <= 0) return;
    touch_texture_lru(rt);

    DrawCmd c{};
    c.kind = CmdKind::BeginRenderTarget;
    c.tex = rt;
    c.canvas_logical_w = std::max(logical_w, 1.0f);
    c.canvas_logical_h = std::max(logical_h, 1.0f);
    c.fill_top = clear_col;
    c.clear_target = clear;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::end_render_target() {
    if (!in_frame_) return;
    DrawCmd c{};
    c.kind = CmdKind::EndRenderTarget;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::clear_render_target_rect(RectF clip_logical, Color4 clear_col) {
    if (!in_frame_ || clip_logical.empty()) return;
    DrawCmd c{};
    c.kind = CmdKind::ClearRect;
    c.clip_rect = clip_logical;
    c.fill_top = clear_col;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::blit_render_target(TextureHandle src_rt, TextureHandle dst_rt) {
    if (!in_frame_ || src_rt == 0u || dst_rt == 0u || src_rt == dst_rt) return;
    touch_texture_lru(src_rt);
    touch_texture_lru(dst_rt);
    DrawCmd c{};
    c.kind = CmdKind::BlitRenderTarget;
    c.tex = src_rt;
    c.tex_secondary = dst_rt;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::draw_mv_quad(const MvQuadParams& params) {
    if (!in_frame_) return;
    if (params.color.a == 0u && params.blend != MvBlend::Multiply) return;
    if (params.clip_enabled && params.clip_rect.empty()) return;
    if (params.tex != 0u) touch_texture_lru(params.tex);

    const std::uint32_t base_v = static_cast<std::uint32_t>(vertices_.size());
    const std::uint32_t base_i = static_cast<std::uint32_t>(indices_.size());
    const std::uint32_t packed = params.color.pack_abgr();

    for (int i = 0; i < 4; ++i) {
        vertices_.push_back(Vertex2D{
            params.pos_xy[i * 2 + 0],
            params.pos_xy[i * 2 + 1],
            params.uv_xy[i * 2 + 0],
            params.uv_xy[i * 2 + 1],
            packed,
        });
    }
    indices_.push_back(base_v + 0u);
    indices_.push_back(base_v + 1u);
    indices_.push_back(base_v + 2u);
    indices_.push_back(base_v + 0u);
    indices_.push_back(base_v + 2u);
    indices_.push_back(base_v + 3u);

    // Coalesce consecutive state-compatible MvQuad draws into a single indexed batch.
    // Vertex color (tint/opacity) lives per-vertex in Vertex2D::rgba so differing colors still merge.
    if (!draw_cmds_.empty() && draw_cmds_.back().kind == CmdKind::MvQuad &&
        draw_cmds_.back().mv_idx < mv_quads_.size() &&
        draw_cmds_.back().idx_offset + draw_cmds_.back().idx_count == base_i) {
        const MvQuadParams& prev = mv_quads_[draw_cmds_.back().mv_idx];
        auto eq4 = [](const float a[4], const float b[4]) noexcept -> bool {
            return std::fabs(a[0] - b[0]) <= 1e-5f && std::fabs(a[1] - b[1]) <= 1e-5f &&
                   std::fabs(a[2] - b[2]) <= 1e-5f && std::fabs(a[3] - b[3]) <= 1e-5f;
        };
        if (prev.shader == MvShaderKind::Quad && params.shader == MvShaderKind::Quad &&
            !prev.clip_enabled && !params.clip_enabled &&
            prev.blend == params.blend && prev.filter == params.filter &&
            prev.tex == params.tex && prev.is_solid == params.is_solid &&
            prev.src_premultiplied == params.src_premultiplied &&
            eq4(prev.tone, params.tone) && eq4(prev.blend_color, params.blend_color) &&
            eq4(prev.uv_clamp, params.uv_clamp)) {
            draw_cmds_.back().idx_count += 6u;
            ++mv_batched_quad_merges_;
            return;
        }
    }

    const std::uint32_t mv_idx = static_cast<std::uint32_t>(mv_quads_.size());
    mv_quads_.push_back(params);

    DrawCmd c{};
    c.kind = CmdKind::MvQuad;
    c.tex = params.tex;
    c.tex_secondary = 0u;
    c.filter = params.filter;
    c.idx_offset = base_i;
    c.idx_count = 6u;
    c.mv_idx = mv_idx;
    draw_cmds_.push_back(c);
}

ViewportRect Deko3dBackend::canvas_viewport_physical() const noexcept {
    return compute_aspect_fit_viewport(static_cast<int>(render_w_), static_cast<int>(render_h_),
                                       active_scene_log_w_, active_scene_log_h_);
}

RectF Deko3dBackend::canvas_viewport_logical() const noexcept {
    const ViewportRect vp = canvas_viewport_physical();
    const float sx = kLogicalW / static_cast<float>(std::max(render_w_, 1u));
    const float sy = kLogicalH / static_cast<float>(std::max(render_h_, 1u));
    return RectF{static_cast<float>(vp.x) * sx, static_cast<float>(vp.y) * sy,
                 static_cast<float>(vp.w) * sx, static_cast<float>(vp.h) * sy};
}

void Deko3dBackend::present_game_canvas_fit() {
    present_game_canvas_plain(canvas_viewport_logical());
}

void Deko3dBackend::begin_game_canvas(float logical_canvas_w, float logical_canvas_h,
                                      Color4 clear_col, bool clear) {
    if (!in_frame_) return;
    active_scene_log_w_ = std::max(logical_canvas_w, 1.0f);
    active_scene_log_h_ = std::max(logical_canvas_h, 1.0f);
    compute_canvas_physical(active_scene_log_w_, active_scene_log_h_, render_w_, render_h_,
                            active_scene_phys_w_, active_scene_phys_h_);
    DrawCmd c{};
    c.kind = CmdKind::BeginSceneCanvas;
    c.canvas_logical_w = active_scene_log_w_;
    c.canvas_logical_h = active_scene_log_h_;
    c.fill_top = clear_col;
    c.clear_target = clear;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::end_game_canvas() {
    if (!in_frame_) return;
    DrawCmd c{};
    c.kind = CmdKind::EndSceneCanvas;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::compute_canvas_physical(float logical_w, float logical_h,
                                            std::uint32_t render_w, std::uint32_t render_h,
                                            std::uint32_t& out_w, std::uint32_t& out_h) noexcept {
    const float lw = std::max(logical_w, 1.0f);
    const float lh = std::max(logical_h, 1.0f);
    const float rw = static_cast<float>(std::clamp(render_w, 1u, kSceneMaxW));
    const float rh = static_cast<float>(std::clamp(render_h, 1u, kSceneMaxH));
    // Deterministic symmetric-letterbox fit (745x400 -> 1280x688 handheld / 1920x1032 docked).
    const ViewportRect vp = compute_aspect_fit_viewport(static_cast<int>(rw), static_cast<int>(rh), lw, lh);
    out_w = std::clamp(static_cast<std::uint32_t>(std::max(vp.w, 1)), 1u, kSceneMaxW);
    out_h = std::clamp(static_cast<std::uint32_t>(std::max(vp.h, 1)), 1u, kSceneMaxH);
}

void Deko3dBackend::draw_quad(RectF dst, RectF uv, TextureHandle tex, Color4 color, bool is_r8_glyph,
                              SamplerFilter filter) {
    if (!in_frame_ || dst.empty() || color.a == 0u) return;
    if (tex != 0u) touch_texture_lru(tex);

    const std::uint32_t base_v = static_cast<std::uint32_t>(vertices_.size());
    const std::uint32_t base_i = static_cast<std::uint32_t>(indices_.size());
    const std::uint32_t packed = color.pack_abgr();

    const float x0 = dst.x;
    const float y0 = dst.y;
    const float x1 = dst.x + dst.w;
    const float y1 = dst.y + dst.h;
    const float u0 = uv.x;
    const float v0 = uv.y;
    const float u1 = uv.x + uv.w;
    const float v1 = uv.y + uv.h;

    vertices_.push_back(Vertex2D{x0, y0, u0, v0, packed});
    vertices_.push_back(Vertex2D{x1, y0, u1, v0, packed});
    vertices_.push_back(Vertex2D{x1, y1, u1, v1, packed});
    vertices_.push_back(Vertex2D{x0, y1, u0, v1, packed});

    indices_.push_back(base_v + 0u);
    indices_.push_back(base_v + 1u);
    indices_.push_back(base_v + 2u);
    indices_.push_back(base_v + 0u);
    indices_.push_back(base_v + 2u);
    indices_.push_back(base_v + 3u);

    if (!draw_cmds_.empty()) {
        DrawCmd& prev = draw_cmds_.back();
        if (prev.kind == CmdKind::MeshBatch &&
            prev.tex == tex &&
            prev.is_r8_glyph == is_r8_glyph &&
            prev.filter == filter &&
            prev.idx_offset + prev.idx_count == base_i) {
            prev.idx_count += 6u;
            return;
        }
    }

    DrawCmd c{};
    c.kind = CmdKind::MeshBatch;
    c.tex = tex;
    c.is_r8_glyph = is_r8_glyph;
    c.filter = filter;
    c.idx_offset = base_i;
    c.idx_count = 6u;
    draw_cmds_.push_back(c);
}

void Deko3dBackend::execute_draw_list(FrameSlot& slot) {
    if (draw_cmds_.empty()) return;

#ifndef __SWITCH__
    (void)slot;
    for (const DrawCmd& dc : draw_cmds_) {
        auto check_tex = [&](TextureHandle th) {
            if (th == 0u) return;
            auto it = textures_.find(th);
            if (it == textures_.end()) {
                ++missing_texture_draw_count_;
            }
        };
        if (dc.kind == CmdKind::MeshBatch && dc.tex != 0u) {
            auto it = textures_.find(dc.tex);
            if (it != textures_.end() && !it->second.gpu_ready) {
                ++skipped_unready_draws_;
                continue;
            }
        }
        if (dc.kind == CmdKind::MvQuad && dc.mv_idx < mv_quads_.size()) {
            const MvQuadParams& mq = mv_quads_[dc.mv_idx];
            if (!mq.is_solid && mq.tex != 0u) {
                auto it = textures_.find(mq.tex);
                if (it != textures_.end() && !it->second.gpu_ready) {
                    ++skipped_unready_draws_;
                    continue;
                }
            }
        }
        if (dc.kind == CmdKind::MeshBatch ||
            dc.kind == CmdKind::BeginRenderTarget ||
            dc.kind == CmdKind::BlitRenderTarget ||
            dc.kind == CmdKind::MvQuad) {
            check_tex(dc.tex);
            check_tex(dc.tex_secondary);
        }
        if (dc.kind == CmdKind::MeshBatch || dc.kind == CmdKind::MvQuad ||
            dc.kind == CmdKind::PresentScenePlain) {
            ++sampler_draws_[sampler_slot(dc.filter)];
        }
        if ((dc.kind == CmdKind::BeginSceneCanvas || dc.kind == CmdKind::BeginRenderTarget) &&
            !dc.clear_target) {
            ++rt_noclear_rebinds_;
        }
        if (dc.kind == CmdKind::ClearRect) {
            ++mv_clear_rect_draws_;
        }
        if (dc.kind == CmdKind::MvQuad && dc.mv_idx < mv_quads_.size()) {
            const MvQuadParams& mq = mv_quads_[dc.mv_idx];
            ++mv_blend_draws_[static_cast<std::size_t>(mq.blend) & 3u];
            if (mq.shader == MvShaderKind::Tone) ++mv_tone_draws_;
            if (mq.clip_enabled) ++mv_clipped_draws_;
            if (mq.src_premultiplied) ++mv_premul_draws_;
        }
    }
#else
    DkCmdBuf cmd = slot.cmd;

    if (descriptors_dirty_) {
        dkCmdBufBarrier(cmd, DkBarrier_Full, kDescBarrierFlags);
        descriptors_dirty_ = false;
    }

    DkGpuAddr vtx_gpu = 0u;
    DkGpuAddr idx_gpu = 0u;
    const std::uint32_t vtx_bytes = static_cast<std::uint32_t>(vertices_.size() * sizeof(Vertex2D));
    const std::uint32_t idx_bytes = static_cast<std::uint32_t>(indices_.size() * sizeof(std::uint32_t));
    if (vtx_bytes > 0u && idx_bytes > 0u) {
        vtx_gpu = push_dyn_data(slot, vertices_.data(), vtx_bytes, 16u);
        idx_gpu = push_dyn_data(slot, indices_.data(), idx_bytes, 16u);
    }

    DkImageView swv{};
    dkImageViewDefaults(&swv, &swap_images_[acquired_img_]);

    DkDepthStencilState ds{};
    dkDepthStencilStateDefaults(&ds);
    ds.depthTestEnable = false;
    ds.depthWriteEnable = false;

    DkRasterizerState rs{};
    dkRasterizerStateDefaults(&rs);
    rs.cullMode = DkFace_None;

    DkColorState cs_blend{};
    dkColorStateDefaults(&cs_blend);
    cs_blend.blendEnableMask = 1u;

    DkBlendState bs{};
    dkBlendStateDefaults(&bs);
    bs.srcColorBlendFactor = DkBlendFactor_SrcAlpha;
    bs.dstColorBlendFactor = DkBlendFactor_InvSrcAlpha;
    bs.srcAlphaBlendFactor = DkBlendFactor_One;
    bs.dstAlphaBlendFactor = DkBlendFactor_InvSrcAlpha;

    DkColorWriteState cw{};
    cw.masks = 0u;
    dkColorWriteStateSetMask(&cw, 0u, DkColorMask_RGBA);

    float cur_log_w = kLogicalW;
    float cur_log_h = kLogicalH;
    std::uint32_t cur_rt_w = render_w_;
    std::uint32_t cur_rt_h = render_h_;
    bool rt_is_offscreen = false;

    auto bind_active_rt = [&](const DkImageView& rtv, std::uint32_t rw, std::uint32_t rh,
                              float lw, float lh, bool is_offscreen) {
        cur_rt_w = rw;
        cur_rt_h = rh;
        cur_log_w = lw;
        cur_log_h = lh;
        rt_is_offscreen = is_offscreen;
        const DkViewport vp{0.0f, 0.0f, static_cast<float>(rw), static_cast<float>(rh), 0.0f, 1.0f};
        const DkScissor sc{0u, 0u, rw, rh};
        dkCmdBufBindRenderTarget(cmd, &rtv, nullptr);
        dkCmdBufSetViewports(cmd, 0u, &vp, 1u);
        dkCmdBufSetScissors(cmd, 0u, &sc, 1u);
        dkCmdBufBindDepthStencilState(cmd, &ds);
        dkCmdBufBindRasterizerState(cmd, &rs);
        dkCmdBufBindColorState(cmd, &cs_blend);
        dkCmdBufBindBlendStates(cmd, 0u, &bs, 1u);
        dkCmdBufBindColorWriteState(cmd, &cw);
    };

    // Scope guard guarantees we NEVER leave an offscreen RT or barrier dirty on early return!
    struct RtRestoreGuard {
        bool& offscreen;
        DkCmdBuf cmd;
        const DkImageView& swv;
        std::uint32_t rw;
        std::uint32_t rh;
        const DkColorState& cs;
        const DkBlendState& bs;
        const DkColorWriteState& cw;
        ~RtRestoreGuard() {
            if (offscreen) {
                dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
                dkCmdBufBindRenderTarget(cmd, &swv, nullptr);
                const DkViewport vp{0.0f, 0.0f, static_cast<float>(rw), static_cast<float>(rh), 0.0f, 1.0f};
                const DkScissor sc{0u, 0u, rw, rh};
                dkCmdBufSetViewports(cmd, 0u, &vp, 1u);
                dkCmdBufSetScissors(cmd, 0u, &sc, 1u);
                dkCmdBufBindColorState(cmd, &cs);
                dkCmdBufBindBlendStates(cmd, 0u, &bs, 1u);
                dkCmdBufBindColorWriteState(cmd, &cw);
                offscreen = false;
            }
        }
    } rt_guard{rt_is_offscreen, cmd, swv, render_w_, render_h_, cs_blend, bs, cw};

    bind_active_rt(swv, render_w_, render_h_, kLogicalW, kLogicalH, false);

    int active_pipe = -1; // 1=Mesh, 4=MvQuad, 5=MvTone
    DkGpuAddr sprite_vubo_gpu = 0u;
    float sprite_vubo_lw = 0.0f;
    float sprite_vubo_lh = 0.0f;
    DkGpuAddr mv_vubo_gpu = 0u;
    float mv_vubo_lw = 0.0f;
    float mv_vubo_lh = 0.0f;

    auto bind_mesh_buffers_and_vubo = [&]() -> bool {
        static const DkVtxAttribState attrs[3] = {
            {0, 0, 0,  DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0},
            {0, 0, 8,  DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0},
            {0, 0, 16, DkVtxAttribSize_4x8,  DkVtxAttribType_Unorm, 0},
        };
        static const DkVtxBufferState vbs{sizeof(Vertex2D), 0u};
        dkCmdBufBindVtxAttribState(cmd, attrs, 3u);
        dkCmdBufBindVtxBufferState(cmd, &vbs, 1u);
        dkCmdBufBindVtxBuffer(cmd, 0u, vtx_gpu, vtx_bytes);
        dkCmdBufBindIdxBuffer(cmd, DkIdxFormat_Uint32, idx_gpu);

        if (sprite_vubo_gpu == 0u || sprite_vubo_lw != cur_log_w || sprite_vubo_lh != cur_log_h) {
            SpriteVertUbo vu{};
            vu.viewport[0] = 2.0f / cur_log_w;
            vu.viewport[1] = 2.0f / cur_log_h;
            vu.viewport[2] = cur_log_w;
            vu.viewport[3] = cur_log_h;
            const std::uint32_t vu_sz = align_up(sizeof(vu), DK_UNIFORM_BUF_ALIGNMENT);
            sprite_vubo_gpu = push_dyn_data(slot, &vu, sizeof(vu), DK_UNIFORM_BUF_ALIGNMENT);
            slot.dyn_cursor = align_up(slot.dyn_cursor, DK_UNIFORM_BUF_ALIGNMENT);
            if (!sprite_vubo_gpu) return false;
            sprite_vubo_lw = cur_log_w;
            sprite_vubo_lh = cur_log_h;
            dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 0u, sprite_vubo_gpu, vu_sz);
        } else {
            dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 0u, sprite_vubo_gpu,
                                      align_up(sizeof(SpriteVertUbo), DK_UNIFORM_BUF_ALIGNMENT));
        }
        return true;
    };

    auto lookup_desc = [&](TextureHandle th, std::uint32_t fallback_desc) noexcept -> std::uint32_t {
        if (th == 0u) return fallback_desc;
        auto it = textures_.find(th);
        if (it == textures_.end()) {
            ++missing_texture_draw_count_;
            return fallback_desc;
        }
        return it->second.desc_id;
    };

    for (const DrawCmd& dc : draw_cmds_) {
        if (dc.kind == CmdKind::BeginSceneCanvas) {
            if (!scene_cur_.mem) continue;
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            DkImageView rtv{};
            dkImageViewDefaults(&rtv, &scene_cur_.image);
            bind_active_rt(rtv, active_scene_phys_w_, active_scene_phys_h_,
                           dc.canvas_logical_w, dc.canvas_logical_h, true);
            if (dc.clear_target) {
                const auto cf = dc.fill_top.to_float4();
                dkCmdBufClearColorFloat(cmd, 0u, DkColorMask_RGBA, cf[0], cf[1], cf[2], cf[3]);
            } else {
                ++rt_noclear_rebinds_;
            }
            active_pipe = -1;
            continue;
        }

        if (dc.kind == CmdKind::EndSceneCanvas) {
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            bind_active_rt(swv, render_w_, render_h_, kLogicalW, kLogicalH, false);
            active_pipe = -1;
            continue;
        }

        if (dc.kind == CmdKind::BeginRenderTarget) {
            auto it = textures_.find(dc.tex);
            if (it == textures_.end() || !it->second.mem) continue;
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            DkImageView rtv{};
            dkImageViewDefaults(&rtv, &it->second.image);
            bind_active_rt(rtv, static_cast<std::uint32_t>(it->second.w),
                           static_cast<std::uint32_t>(it->second.h),
                           dc.canvas_logical_w, dc.canvas_logical_h, true);
            if (dc.clear_target) {
                const auto cf = dc.fill_top.to_float4();
                dkCmdBufClearColorFloat(cmd, 0u, DkColorMask_RGBA, cf[0], cf[1], cf[2], cf[3]);
            } else {
                ++rt_noclear_rebinds_;
            }
            active_pipe = -1;
            continue;
        }

        if (dc.kind == CmdKind::EndRenderTarget) {
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            bind_active_rt(swv, render_w_, render_h_, kLogicalW, kLogicalH, false);
            active_pipe = -1;
            continue;
        }

        if (dc.kind == CmdKind::ClearRect) {
            ScissorRect phys{};
            if (compute_scissor_physical(dc.clip_rect, cur_log_w, cur_log_h, cur_rt_w, cur_rt_h, phys)) {
                const DkScissor sc{phys.x, phys.y, phys.w, phys.h};
                dkCmdBufSetScissors(cmd, 0u, &sc, 1u);
                const auto cf = dc.fill_top.to_float4();
                dkCmdBufClearColorFloat(cmd, 0u, DkColorMask_RGBA, cf[0], cf[1], cf[2], cf[3]);
                const DkScissor full{0u, 0u, cur_rt_w, cur_rt_h};
                dkCmdBufSetScissors(cmd, 0u, &full, 1u);
                ++mv_clear_rect_draws_;
            }
            continue;
        }

        if (dc.kind == CmdKind::BlitRenderTarget) {
            auto sit = textures_.find(dc.tex);
            auto dit = textures_.find(dc.tex_secondary);
            if (sit == textures_.end() || dit == textures_.end() ||
                !sit->second.mem || !dit->second.mem) {
                continue;
            }
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            DkImageView sv{};
            dkImageViewDefaults(&sv, &sit->second.image);
            DkImageView dv{};
            dkImageViewDefaults(&dv, &dit->second.image);
            const DkImageRect sr{0u, 0u, 0u, static_cast<std::uint32_t>(sit->second.w),
                                 static_cast<std::uint32_t>(sit->second.h), 1u};
            const DkImageRect dr{0u, 0u, 0u, static_cast<std::uint32_t>(dit->second.w),
                                 static_cast<std::uint32_t>(dit->second.h), 1u};
            dkCmdBufBlitImage(cmd, &sv, &sr, &dv, &dr, DkBlitFlag_FilterLinear, 0u);
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            continue;
        }

        if (dc.kind == CmdKind::MvQuad) {
            if (!vtx_gpu || !idx_gpu || dc.idx_count == 0u || dc.mv_idx >= mv_quads_.size()) continue;
            const MvQuadParams& mq = mv_quads_[dc.mv_idx];
            if (!mq.is_solid && mq.tex != 0u) {
                auto it = textures_.find(mq.tex);
                if (it != textures_.end() && !it->second.gpu_ready) {
                    ++skipped_unready_draws_;
                    continue;
                }
            }
            execute_mv_quad_cmd(slot, dc, mq, vtx_gpu, vtx_bytes, idx_gpu,
                                cur_log_w, cur_log_h, cur_rt_w, cur_rt_h, active_pipe,
                                mv_vubo_gpu, mv_vubo_lw, mv_vubo_lh);
            ++sampler_draws_[sampler_slot(dc.filter)];
            ++mv_blend_draws_[static_cast<std::size_t>(mq.blend) & 3u];
            if (mq.shader == MvShaderKind::Tone) ++mv_tone_draws_;
            if (mq.clip_enabled) ++mv_clipped_draws_;
            if (mq.src_premultiplied) ++mv_premul_draws_;
            dkCmdBufBindColorState(cmd, &cs_blend);
            dkCmdBufBindBlendStates(cmd, 0u, &bs, 1u);
            continue;
        }

        const float px_size_x = cur_log_w / static_cast<float>(std::max(cur_rt_w, 1u));
        const float px_size_y = cur_log_h / static_cast<float>(std::max(cur_rt_h, 1u));

        if (dc.kind == CmdKind::PresentScenePlain) {
            if (!vtx_gpu || !idx_gpu || dc.idx_count == 0u) continue;
            if (active_pipe != 1) {
                const DkShader* sh[2] = {&shaders_[kShSpriteVsh], &shaders_[kShSpriteFsh]};
                dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, sh, 2u);
                if (!bind_mesh_buffers_and_vubo()) return;
                active_pipe = 1;
            }
            DkColorState cs_noblend{};
            dkColorStateDefaults(&cs_noblend);
            cs_noblend.blendEnableMask = 0u;
            dkCmdBufBindColorState(cmd, &cs_noblend);

            SpriteFragUbo sfu{};
            sfu.params[0] = 0.0f; // Standard unmodified linear RGBA8 sampling (ZERO sharpening)
            sfu.params[1] = 1.0f;
            sfu.params[2] = px_size_x;
            sfu.params[3] = px_size_y;

            const std::uint32_t sfu_sz = align_up(sizeof(sfu), DK_UNIFORM_BUF_ALIGNMENT);
            const DkGpuAddr sfu_addr = push_dyn_data(slot, &sfu, sizeof(sfu), DK_UNIFORM_BUF_ALIGNMENT);
            slot.dyn_cursor = align_up(slot.dyn_cursor, DK_UNIFORM_BUF_ALIGNMENT);
            if (!sfu_addr) return;
            dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 3u, sfu_addr, sfu_sz);

            const std::uint32_t desc = scene_cur_.mem ? kDescSceneCur : kDescWhite;
            dkCmdBufBindTexture(cmd, DkStage_Fragment, 0u,
                                dkMakeTextureHandle(desc, sampler_slot(dc.filter)));
            ++sampler_draws_[sampler_slot(dc.filter)];
            dkCmdBufDrawIndexed(cmd, DkPrimitive_Triangles, dc.idx_count, 1u, dc.idx_offset, 0, 0u);

            dkCmdBufBindColorState(cmd, &cs_blend);
            dkCmdBufBindBlendStates(cmd, 0u, &bs, 1u);
        } else if (dc.kind == CmdKind::MeshBatch) {
            if (!vtx_gpu || !idx_gpu || dc.idx_count == 0u) continue;
            if (dc.tex != 0u) {
                auto it = textures_.find(dc.tex);
                if (it != textures_.end() && !it->second.gpu_ready) {
                    ++skipped_unready_draws_;
                    continue;
                }
            }
            if (active_pipe != 1) {
                const DkShader* sh[2] = {&shaders_[kShSpriteVsh], &shaders_[kShSpriteFsh]};
                dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, sh, 2u);
                if (!bind_mesh_buffers_and_vubo()) return;
                active_pipe = 1;
            }

            SpriteFragUbo sfu{};
            sfu.params[0] = dc.is_r8_glyph ? 1.0f : 0.0f;
            sfu.params[1] = 1.18f;
            sfu.params[2] = px_size_x;
            sfu.params[3] = px_size_y;

            const std::uint32_t sfu_sz = align_up(sizeof(sfu), DK_UNIFORM_BUF_ALIGNMENT);
            const DkGpuAddr sfu_addr = push_dyn_data(slot, &sfu, sizeof(sfu), DK_UNIFORM_BUF_ALIGNMENT);
            slot.dyn_cursor = align_up(slot.dyn_cursor, DK_UNIFORM_BUF_ALIGNMENT);
            if (!sfu_addr) return;
            dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 3u, sfu_addr, sfu_sz);

            const std::uint32_t desc = (dc.tex == 0u) ? kDescWhite : lookup_desc(dc.tex, kDescWhite);
            dkCmdBufBindTexture(cmd, DkStage_Fragment, 0u,
                                dkMakeTextureHandle(desc, sampler_slot(dc.filter)));
            ++sampler_draws_[sampler_slot(dc.filter)];
            dkCmdBufDrawIndexed(cmd, DkPrimitive_Triangles, dc.idx_count, 1u, dc.idx_offset, 0, 0u);
        }
    }
#endif
}

#ifdef __SWITCH__
[[gnu::noinline]] void Deko3dBackend::execute_mv_quad_cmd(
    FrameSlot& slot, const DrawCmd& dc, const MvQuadParams& mq,
    DkGpuAddr vtx_gpu, std::uint32_t vtx_bytes, DkGpuAddr idx_gpu,
    float cur_log_w, float cur_log_h, std::uint32_t cur_rt_w, std::uint32_t cur_rt_h,
    int& active_pipe, DkGpuAddr& mv_vubo_gpu, float& mv_vubo_lw, float& mv_vubo_lh) {
    DkCmdBuf cmd = slot.cmd;

    const bool is_tone = (mq.shader == MvShaderKind::Tone);
    const int target_pipe = is_tone ? 5 : 4;
    if (active_pipe != target_pipe) {
        const DkShader* sh[2] = {&shaders_[kShMvQuadVsh],
                                 &shaders_[is_tone ? kShMvToneFsh : kShMvQuadFsh]};
        dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, sh, 2u);

        static const DkVtxAttribState attrs[3] = {
            {0, 0, 0,  DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0},
            {0, 0, 8,  DkVtxAttribSize_2x32, DkVtxAttribType_Float, 0},
            {0, 0, 16, DkVtxAttribSize_4x8,  DkVtxAttribType_Unorm, 0},
        };
        static const DkVtxBufferState vbs{sizeof(Vertex2D), 0u};
        dkCmdBufBindVtxAttribState(cmd, attrs, 3u);
        dkCmdBufBindVtxBufferState(cmd, &vbs, 1u);
        dkCmdBufBindVtxBuffer(cmd, 0u, vtx_gpu, vtx_bytes);
        dkCmdBufBindIdxBuffer(cmd, DkIdxFormat_Uint32, idx_gpu);
        active_pipe = target_pipe;
    }

    if (mv_vubo_gpu == 0u || mv_vubo_lw != cur_log_w || mv_vubo_lh != cur_log_h) {
        SpriteVertUbo vu{};
        vu.viewport[0] = 2.0f / cur_log_w;
        vu.viewport[1] = 2.0f / cur_log_h;
        vu.viewport[2] = cur_log_w;
        vu.viewport[3] = cur_log_h;
        mv_vubo_gpu = push_dyn_data(slot, &vu, sizeof(vu), DK_UNIFORM_BUF_ALIGNMENT);
        slot.dyn_cursor = align_up(slot.dyn_cursor, DK_UNIFORM_BUF_ALIGNMENT);
        if (!mv_vubo_gpu) return;
        mv_vubo_lw = cur_log_w;
        mv_vubo_lh = cur_log_h;
    }
    dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 0u, mv_vubo_gpu,
                              align_up(sizeof(SpriteVertUbo), DK_UNIFORM_BUF_ALIGNMENT));

    // Premultiplied-alpha MV blendFunc pairs (fragment shaders emit (rgb * a, a)):
    //   Normal   : (One, InvSrcAlpha, One, InvSrcAlpha)
    //   Add      : (One, One, One, One) — Porter-Duff `lighter`, matches opaque canvas (da==1)
    //              and avoids darkening/alpha-squaring inside transparent offscreen RTs (da<1)
    //   Multiply : (DstColor, InvSrcAlpha, DstAlpha, InvSrcAlpha)
    //   Screen   : (One, InvSrcColor, One, InvSrcAlpha)
    DkColorState cs{};
    dkColorStateDefaults(&cs);
    cs.blendEnableMask = 1u;
    DkBlendState bs{};
    dkBlendStateDefaults(&bs);
    bs.colorBlendOp = DkBlendOp_Add;
    bs.alphaBlendOp = DkBlendOp_Add;
    const MvBlendFactors bf = mv_blend_factors(mq.blend);
    bs.srcColorBlendFactor = to_dk_blend_factor(bf.src_color);
    bs.dstColorBlendFactor = to_dk_blend_factor(bf.dst_color);
    bs.srcAlphaBlendFactor = to_dk_blend_factor(bf.src_alpha);
    bs.dstAlphaBlendFactor = to_dk_blend_factor(bf.dst_alpha);
    dkCmdBufBindColorState(cmd, &cs);
    dkCmdBufBindBlendStates(cmd, 0u, &bs, 1u);

    std::uint32_t tex_desc = kDescWhite;
    if (mq.tex != 0u) {
        auto it = textures_.find(mq.tex);
        if (it == textures_.end()) {
            ++missing_texture_draw_count_;
        } else {
            tex_desc = it->second.desc_id;
        }
    }

    DkGpuAddr fubo_gpu = 0u;
    std::uint32_t fubo_sz = 0u;
    if (!is_tone) {
        MvQuadFragUbo u{};
        std::memcpy(u.uv_clamp, mq.uv_clamp, sizeof(u.uv_clamp));
        u.tone[0] = std::clamp(mq.tone[0], -1.0f, 1.0f);
        u.tone[1] = std::clamp(mq.tone[1], -1.0f, 1.0f);
        u.tone[2] = std::clamp(mq.tone[2], -1.0f, 1.0f);
        u.tone[3] = std::clamp(mq.tone[3], 0.0f, 1.0f);
        std::memcpy(u.blend_color, mq.blend_color, sizeof(u.blend_color));
        u.blend_color[3] = std::clamp(u.blend_color[3], 0.0f, 1.0f);
        u.flags[0] = mq.is_solid ? 1.0f : 0.0f;
        u.flags[1] = mq.src_premultiplied ? 1.0f : 0.0f;
        fubo_sz = align_up(sizeof(u), DK_UNIFORM_BUF_ALIGNMENT);
        fubo_gpu = push_dyn_data(slot, &u, sizeof(u), DK_UNIFORM_BUF_ALIGNMENT);
    } else {
        MvToneFragUbo u{};
        std::memcpy(u.uv_clamp, mq.uv_clamp, sizeof(u.uv_clamp));
        float* rows[4] = {u.row_r, u.row_g, u.row_b, u.row_a};
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) rows[r][c] = mq.color_matrix.m[r * 5 + c];
            u.offset[r] = mq.color_matrix.m[r * 5 + 4];
        }
        u.flags[0] = mq.is_solid ? 1.0f : 0.0f;
        u.flags[1] = std::clamp(mq.matrix_mix, 0.0f, 1.0f);
        u.flags[2] = mq.src_premultiplied ? 1.0f : 0.0f;
        fubo_sz = align_up(sizeof(u), DK_UNIFORM_BUF_ALIGNMENT);
        fubo_gpu = push_dyn_data(slot, &u, sizeof(u), DK_UNIFORM_BUF_ALIGNMENT);
    }
    slot.dyn_cursor = align_up(slot.dyn_cursor, DK_UNIFORM_BUF_ALIGNMENT);
    if (!fubo_gpu) return;

    dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 3u, fubo_gpu, fubo_sz);
    dkCmdBufBindTexture(cmd, DkStage_Fragment, 0u,
                        dkMakeTextureHandle(tex_desc, sampler_slot(mq.filter)));

    if (mq.clip_enabled) {
        // Window mask: logical RT rect -> physical scissor (clamped to the bound target).
        ScissorRect phys{};
        if (!compute_scissor_physical(mq.clip_rect, cur_log_w, cur_log_h, cur_rt_w, cur_rt_h, phys)) return;
        const DkScissor sc{phys.x, phys.y, phys.w, phys.h};
        dkCmdBufSetScissors(cmd, 0u, &sc, 1u);
        dkCmdBufDrawIndexed(cmd, DkPrimitive_Triangles, dc.idx_count, 1u, dc.idx_offset, 0, 0u);
        const DkScissor full{0u, 0u, cur_rt_w, cur_rt_h};
        dkCmdBufSetScissors(cmd, 0u, &full, 1u);
        return;
    }
    dkCmdBufDrawIndexed(cmd, DkPrimitive_Triangles, dc.idx_count, 1u, dc.idx_offset, 0, 0u);
}
#endif

ColorMatrix45 ColorMatrix45::hue(float degrees) noexcept {
    const float rad = degrees / 180.0f * 3.14159265358979323846f;
    const float cos_r = std::cos(rad);
    const float sin_r = std::sin(rad);
    constexpr float w = 1.0f / 3.0f;
    const float sqr_w = std::sqrt(w);
    const float a = cos_r + (1.0f - cos_r) * w;
    const float b = w * (1.0f - cos_r) - sqr_w * sin_r;
    const float c = w * (1.0f - cos_r) + sqr_w * sin_r;
    ColorMatrix45 t{};
    t.m[0] = a; t.m[1] = b; t.m[2] = c;
    t.m[5] = c; t.m[6] = a; t.m[7] = b;
    t.m[10] = b; t.m[11] = c; t.m[12] = a;
    return t;
}

void Deko3dBackend::end_frame() {
    if (!in_frame_ || acquired_img_ < 0) return;

    FrameSlot& s = slots_[cur_slot_];

    // CRITICAL: Flush mid-frame texture/glyph uploads RIGHT BEFORE execute_draw_list
    // so newly rasterized glyphs upload BEFORE their draw batch runs in the SAME frame!
    (void)record_pending_uploads(s, /*mid_frame_pass=*/true);

    // Coalesce ALL CopyBufferToImage uploads for this frame (begin_frame + direct create +
    // direct subrects + mid-frame flush) into ONE single GPU image/L2/shader barrier!
    if (uploads_need_barrier_) {
#ifdef __SWITCH__
        if (!failed_ && s.cmd) {
            dkCmdBufBarrier(s.cmd, DkBarrier_Full, kUploadBarrierFlags);
        }
#endif
        uploads_need_barrier_ = false;
        ++coalesced_upload_barriers_;
    }

#ifdef __SWITCH__
    if (!failed_ && queue_ && !dkQueueIsInErrorState(queue_)) {
        execute_draw_list(s);
        dkCmdBufBarrier(s.cmd, DkBarrier_Fragments, 0u);
        const DkCmdList cmd_list = dkCmdBufFinishList(s.cmd);
        dkQueueSubmitCommands(queue_, cmd_list);
        dkQueueSignalFence(queue_, &s.fence, true);
        dkQueuePresentImage(queue_, swapchain_, acquired_img_);
        dkQueueFlush(queue_);
        if (dkQueueIsInErrorState(queue_)) {
            failed_ = true;
        } else {
            s.fence_armed = true;
        }
    }
#else
    if (!failed_) {
        execute_draw_list(s);
        s.fence_armed = true;
        s.host_fence_signaled = false;
    }
#endif

    // Now that draw_cmds_ have executed against textures_, safely erase deferred mid-frame destroys
    // and move their GPU allocations into slot `s.retired` (freed after `s.fence` completes).
    finalize_deferred_destroys(s);

    acquired_img_ = -1;
    in_frame_ = false;
    cur_slot_ = (cur_slot_ + 1u) % kFrameSlots;
}

#ifndef __SWITCH__
void Deko3dBackend::set_host_descriptor_limit_for_test(std::size_t max_dyn_descs) {
    free_descs_.clear();
    const std::size_t clamped = std::min<std::size_t>(max_dyn_descs, kMaxDescs - kDynDescBase);
    max_dyn_descs_ = clamped;
    free_descs_.reserve(clamped);
    for (std::size_t i = clamped; i > 0u; --i) {
        free_descs_.push_back(static_cast<std::uint32_t>(kDynDescBase + i - 1u));
    }
}

void Deko3dBackend::signal_host_fences_for_test() noexcept {
    for (FrameSlot& slot : slots_) {
        if (slot.fence_armed) {
            slot.host_fence_signaled = true;
        }
    }
}

bool Deko3dBackend::host_is_texture_uploaded(TextureHandle h) const noexcept {
    auto it = textures_.find(h);
    return it != textures_.end() && it->second.host_uploaded;
}
#endif

} // namespace winter::rhi
