/*
 * runtime/d3d9_bridge/dxvk_backend.cpp
 *
 * Real D3D9 graphics backend powered by dxvk-native (libdxvk_d3d9.so -> Vulkan).
 * Bridges 32-bit guest Win32 D3D9 COM handles, structs, and Lock/Unlock memory
 * mappings cleanly to 64-bit native dxvk-native interfaces.
 */
#ifdef DW8_ENABLE_DXVK_NATIVE

#include "dxvk_backend.h"
#include "ui_glyphs.h"
#include "../core/mem.h"
#include "../win32/dw8_window_bridge.h"

#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32) && !defined(__ANDROID__)
#include <dlfcn.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {
__attribute__((weak)) void  dw8_sdl_shutdown(void);
__attribute__((weak)) void *dw8_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title);
}
#endif

#ifdef __ANDROID__
extern "C" {
__attribute__((weak)) int      dw8_android_begin_present(void);
__attribute__((weak)) void     dw8_android_end_present(void);
__attribute__((weak)) uint32_t dw8_android_get_surface_generation(void);
__attribute__((weak)) int      dw8_android_wait_for_surface(uint32_t timeout_ms);
}
#endif

/* Verify ABI assumptions for structs directly copied between 32-bit guest and 64-bit host */
static_assert(sizeof(D3DDISPLAYMODE) == 16, "D3DDISPLAYMODE layout mismatch");
static_assert(sizeof(D3DVIEWPORT9) == 24, "D3DVIEWPORT9 layout mismatch");
static_assert(sizeof(RECT) == 16, "RECT layout mismatch");
static_assert(sizeof(D3DRECT) == 16, "D3DRECT layout mismatch");
static_assert(sizeof(POINT) == 8, "POINT layout mismatch");
static_assert(sizeof(D3DSURFACE_DESC) == 32, "D3DSURFACE_DESC layout mismatch");
static_assert(sizeof(D3DVERTEXBUFFER_DESC) == 24, "D3DVERTEXBUFFER_DESC layout mismatch");
static_assert(sizeof(D3DINDEXBUFFER_DESC) == 20, "D3DINDEXBUFFER_DESC layout mismatch");
static_assert(sizeof(D3DVERTEXELEMENT9) == 8, "D3DVERTEXELEMENT9 layout mismatch");
static_assert(sizeof(D3DMATRIX) == 64, "D3DMATRIX layout mismatch");
static_assert(sizeof(D3DCAPS9) == 304, "D3DCAPS9 layout mismatch");
static_assert(sizeof(D3DVOLUME_DESC) == 28, "D3DVOLUME_DESC layout mismatch");
static_assert(sizeof(D3DBOX) == 24, "D3DBOX layout mismatch");
static_assert(sizeof(D3DGAMMARAMP) == 1536, "D3DGAMMARAMP layout mismatch");

namespace {

struct ObjEntry {
    IUnknown           *ptr = nullptr;
    dw8_d3d9_obj_kind_t kind = DW8_D3D9_KIND_D3D9;
    uint32_t            length_bytes = 0;
    uint32_t            format = 0;
    uint32_t            width = 0;
    uint32_t            height = 0;
    uint32_t            depth = 0;
    uint32_t            usage = 0;
    uint32_t            guest_focus_hwnd = 0;
    uint32_t            slot_idx = 0;
    uint32_t            parent_va = 0;
    bool                has_shadow = false;
};

/*
 * Compact O(1) collision-free object slot table (16,384 x 64 B = 1.00 MiB, down from 4.00 MiB).
 * Every 32-byte guest D3D9 COM object stores a 32-bit slot tag at guest_va + 0x18:
 *   0xD3000000u | ((gen & 0xFFu) << 16) | (slot_idx & 0x3FFFu)   (slot_idx in 1..16383)
 * Also embeds inline VB/IB linear shadow state so dynamic buffer Lock/Unlock runs with
 * zero mutex contention and zero unordered_map probing.
 */
static constexpr uint32_t kObjSlotMagicMask = 0xFF00C000u;
static constexpr uint32_t kObjSlotMagicVal  = 0xD3000000u;
static constexpr uint32_t kObjSlotCap       = 16384u; /* slot 0 reserved as invalid */

struct alignas(64) ObjSlot {
    std::atomic<uint32_t>   tag{0};               /* +0x00: 0 when free, else tagged generation|idx */
    std::atomic<uint32_t>   va{0};                /* +0x04: guest_va */
    std::atomic<IUnknown *> ptr{nullptr};         /* +0x08: real DXVK COM pointer */
    uint32_t                length_bytes{0};      /* +0x10 */
    uint32_t                format{0};            /* +0x14 */
    uint32_t                width{0};             /* +0x18 */
    uint32_t                height{0};            /* +0x1C */
    uint32_t                usage{0};             /* +0x20 */
    uint8_t                 kind{0};              /* +0x24 */
    uint8_t                 gen{0};               /* +0x25 */
    uint8_t                 buf_locked{0};        /* +0x26: 0=unlocked, 1=rw, 2=readonly */
    uint8_t                 buf_ever_unlocked{0}; /* +0x27 */
    void                   *buf_real_ptr{nullptr};/* +0x28 */
    uint32_t                buf_shadow_va{0};     /* +0x30 */
    uint32_t                buf_shadow_cap{0};    /* +0x34 */
    uint32_t                buf_lock_va{0};       /* +0x38: buf_shadow_va + offset */
    uint32_t                buf_linear_size{0};   /* +0x3C */
};
static_assert(sizeof(ObjSlot) == 64, "ObjSlot must fit in one 64-byte cache line");

ObjSlot  g_obj_slots[kObjSlotCap];
uint16_t g_slot_freelist[kObjSlotCap];
uint32_t g_slot_free_cnt = 0;
uint32_t g_slot_next     = 1u;

struct LockShadow {
    uint32_t shadow_va = 0;
    uint32_t shadow_cap = 0;
    void    *real_ptr = nullptr;
    uint32_t pitch = 0;
    uint32_t rows = 0;
    uint32_t slice_pitch = 0;
    uint32_t slices = 0;
    uint32_t copy_row_bytes = 0;
    uint32_t linear_size = 0; /* non-zero for overflow VB/IB linear lock */
    uint32_t flags = 0;
    bool     has_subrect = false;
    bool     ever_unlocked = false;
    bool     locked = false;
};

/* Lock ordering invariant: g_mtx -> g_slot_stripes -> g_extra_locks_mtx */
static constexpr uint32_t kSlotStripes = 256u;
std::recursive_mutex g_slot_stripes[kSlotStripes];

struct ExtraBufLock {
    void    *real_ptr = nullptr;
    uint32_t shadow_va = 0;
    uint32_t lock_va = 0;
    uint32_t linear_size = 0;
    uint32_t flags = 0;
};
std::mutex g_extra_locks_mtx;
std::unordered_map<uint32_t, std::vector<ExtraBufLock>> g_extra_buf_locks;

std::recursive_mutex g_mtx;
std::unordered_map<uint32_t, ObjEntry>              g_guest_to_obj;
std::unordered_map<IUnknown *, uint32_t>            g_real_to_guest;
std::unordered_map<uint64_t, LockShadow>            g_shadows;
std::unordered_map<uint32_t, std::vector<uint64_t>> g_obj_shadow_keys;
std::unordered_map<uint32_t, std::vector<uint32_t>> g_parent_children;
uint32_t                                            g_stale_evict_logs = 0;
std::atomic<uint32_t>                               g_extra_buf_lock_count{0};

static void free_shadows_for_object_locked(uint32_t guest_obj);

std::atomic<IDirect3DDevice9 *> g_active_device{nullptr};
std::atomic<uint32_t>           g_active_device_va{0};
std::atomic<bool>               g_backend_active{false};
std::atomic<bool>               g_has_dump_frames{false};
std::atomic<uint32_t>           g_in_present{0};
std::atomic<uint32_t>           g_android_surface_gen{0};

/* DXVK ID3D9VkInteropDevice (2eaa4b89-0107-4bdb-87f7-0f541c493ce0) exposes DXVK's internal
 * D3D9Multithread ScopedDeviceLock so bridge Create/Lock/Unlock/Release pairs stay serialized
 * with concurrent background streaming threads using the same lock as Draw/Present. */
struct DW8DxvkInteropDevice : public IUnknown {
    virtual void STDMETHODCALLTYPE GetVulkanHandles(void *pInstance, void *pPhysDev, void *pDevice) = 0;
    virtual void STDMETHODCALLTYPE GetSubmissionQueue(void *pQueue, uint32_t *pQueueIndex, uint32_t *pQueueFamilyIndex) = 0;
    virtual void STDMETHODCALLTYPE TransitionTextureLayout(void *pTexture, const void *pSubresources, uint32_t OldLayout, uint32_t NewLayout) = 0;
    virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
    virtual void STDMETHODCALLTYPE LockSubmissionQueue() = 0;
    virtual void STDMETHODCALLTYPE ReleaseSubmissionQueue() = 0;
    virtual void STDMETHODCALLTYPE LockDevice() = 0;
    virtual void STDMETHODCALLTYPE UnlockDevice() = 0;
    virtual bool STDMETHODCALLTYPE WaitForResource(IDirect3DResource9 *pResource, DWORD MapFlags) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateImage(const void *desc, IDirect3DResource9 **ppResult) = 0;
};

static constexpr GUID kIID_ID3D9VkInteropDevice = {
    0x2eaa4b89u, 0x0107u, 0x4bdbu, { 0x87u, 0xf7u, 0x0fu, 0x54u, 0x1cu, 0x49u, 0x3cu, 0xe0u }
};

std::atomic<DW8DxvkInteropDevice *> g_active_ext_dev{nullptr};
std::recursive_timed_mutex            g_dxvk_scene_mtx;
std::atomic<uint64_t>                 g_render_thread_token{0u};
std::atomic<uint64_t>                 g_next_thread_token{1u};
std::atomic<bool>                     g_bg_streaming_dirty{false};
thread_local uint64_t                 t_thread_token = 0u;
thread_local uint32_t                 g_tls_scene_lock_depth = 0u;
thread_local uint32_t                 g_tls_frame_scene_held = 0u;
thread_local uint32_t                 g_tls_nested_begin_scene = 0u;
thread_local bool                     g_tls_frame_had_bg_dirty = false;

static inline uint64_t get_thread_token() {
    uint64_t tok = t_thread_token;
    if (__builtin_expect(tok == 0u, 0)) {
        tok = g_next_thread_token.fetch_add(1u, std::memory_order_relaxed);
        if (tok == 0u) tok = g_next_thread_token.fetch_add(1u, std::memory_order_relaxed);
        t_thread_token = tok;
    }
    return tok;
}

static inline void note_render_thread(bool force_claim) {
    const uint64_t tok = get_thread_token();
    if (force_claim) {
        if (g_render_thread_token.load(std::memory_order_relaxed) != tok) {
            g_render_thread_token.store(tok, std::memory_order_release);
        }
    } else {
        uint64_t expected = 0u;
        if (g_render_thread_token.load(std::memory_order_relaxed) == 0u) {
            g_render_thread_token.compare_exchange_strong(expected, tok, std::memory_order_acq_rel);
        }
    }
}

/* Always acquire BEFORE g_mtx / g_slot_stripes to preserve strict lock hierarchy:
 * g_dxvk_scene_mtx -> g_mtx -> g_slot_stripes -> g_extra_locks_mtx. */
struct DxvkDeviceLockGuard {
    bool locked = false;
    explicit DxvkDeviceLockGuard(bool acquire = true) {
        if (!acquire) return;
        const uint64_t tok = get_thread_token();
        const uint64_t rtok = g_render_thread_token.load(std::memory_order_acquire);
        const bool is_bg = (rtok != 0u && tok != rtok);
        if (is_bg) {
            g_bg_streaming_dirty.store(true, std::memory_order_release);
        }
        if (g_tls_scene_lock_depth == 0u && g_tls_frame_scene_held == 0u) {
            if (is_bg) {
                locked = g_dxvk_scene_mtx.try_lock_for(std::chrono::milliseconds(25));
            } else {
                g_dxvk_scene_mtx.lock();
                locked = true;
            }
        }
        ++g_tls_scene_lock_depth;
    }
    ~DxvkDeviceLockGuard() {
        if (g_tls_scene_lock_depth > 0u) {
            --g_tls_scene_lock_depth;
        }
        if (locked) {
            g_dxvk_scene_mtx.unlock();
        }
    }
    DxvkDeviceLockGuard(const DxvkDeviceLockGuard &) = delete;
    DxvkDeviceLockGuard &operator=(const DxvkDeviceLockGuard &) = delete;
};

static inline void enter_render_frame_gate(bool force_claim_render_thread) {
    note_render_thread(force_claim_render_thread);
    const uint64_t tok = get_thread_token();
    if (g_render_thread_token.load(std::memory_order_acquire) != tok) {
        return;
    }
    if (g_tls_frame_scene_held == 0u) {
        g_dxvk_scene_mtx.lock();
        g_tls_frame_scene_held = 1u;
    }
    if (__builtin_expect(g_bg_streaming_dirty.exchange(false, std::memory_order_acq_rel), 0)) {
        g_tls_frame_had_bg_dirty = true;
    }
}

static inline void leave_render_frame_gate(bool flush_if_bg_dirty) {
    (void)flush_if_bg_dirty;
    if (g_tls_frame_scene_held > 0u) {
        g_tls_frame_had_bg_dirty = false;
        g_tls_frame_scene_held = 0u;
        g_dxvk_scene_mtx.unlock();
    } else {
        g_tls_frame_had_bg_dirty = false;
    }
    g_tls_nested_begin_scene = 0u;
}

struct DumpEntry {
    uint32_t    frame_num = 0;
    std::string ppm_path;
};

std::vector<DumpEntry> g_dump_frames;

static const D3DDISPLAYMODE kStdDw8Modes[] = {
    {  640,  480, 60, D3DFMT_X8R8G8B8 },
    {  800,  600, 60, D3DFMT_X8R8G8B8 },
    { 1024,  768, 60, D3DFMT_X8R8G8B8 },
    { 1280,  720, 60, D3DFMT_X8R8G8B8 },
    { 1280,  768, 60, D3DFMT_X8R8G8B8 },
    { 1280,  960, 60, D3DFMT_X8R8G8B8 },
    { 1280, 1024, 60, D3DFMT_X8R8G8B8 },
    { 1600,  900, 60, D3DFMT_X8R8G8B8 },
    { 1600, 1200, 60, D3DFMT_X8R8G8B8 },
    { 1920, 1080, 60, D3DFMT_X8R8G8B8 },
    { 1920, 1200, 60, D3DFMT_X8R8G8B8 },
};

static std::vector<D3DDISPLAYMODE> build_adapter_modes(IDirect3D9 *d3d, uint32_t adapter, D3DFORMAT fmt) {
    std::vector<D3DDISPLAYMODE> modes;
    if (d3d) {
        uint32_t n = d3d->GetAdapterModeCount(adapter, fmt);
        modes.reserve(n + 16);
        for (uint32_t i = 0; i < n; ++i) {
            D3DDISPLAYMODE dm{};
            if (SUCCEEDED(d3d->EnumAdapterModes(adapter, fmt, i, &dm))) {
                modes.push_back(dm);
            }
        }
    }
    if (fmt == D3DFMT_X8R8G8B8 || fmt == D3DFMT_A8R8G8B8) {
        for (const auto &stdm : kStdDw8Modes) {
            bool found = false;
            for (const auto &m : modes) {
                if (m.Width == stdm.Width && m.Height == stdm.Height) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                D3DDISPLAYMODE add = stdm;
                add.Format = fmt;
                modes.push_back(add);
            }
        }
    }
    return modes;
}

static inline uint64_t make_lock_key(uint32_t guest_obj, uint16_t subres) {
    return (static_cast<uint64_t>(guest_obj) << 16) | static_cast<uint64_t>(subres);
}

static inline uint32_t hr_u32(HRESULT hr) {
    return static_cast<uint32_t>(hr);
}

static inline bool is_valid_guest_com_va(uint32_t va) {
    if (__builtin_expect((va & 15u) != 0u, 0)) return false;
    if (__builtin_expect(va >= DW8_COM_ARENA_BASE && va + 32u <= DW8_COM_ARENA_END, 1)) return true;
    return (va >= DW8_HEAP_BASE && va + 32u <= DW8_HEAP_END);
}

static inline ObjSlot *lookup_slot(uint32_t guest_va) {
    if (__builtin_expect(!is_valid_guest_com_va(guest_va), 0)) return nullptr;
    uint32_t gtag = __atomic_load_n(
        reinterpret_cast<const uint32_t *>(DW8_PTR(guest_va + 0x18u)),
        __ATOMIC_ACQUIRE);
    if (__builtin_expect((gtag & kObjSlotMagicMask) != kObjSlotMagicVal, 0)) return nullptr;
    uint32_t idx = gtag & 0x3FFFu;
    if (__builtin_expect(idx == 0u, 0)) return nullptr;
    ObjSlot &s = g_obj_slots[idx];
    if (__builtin_expect(s.tag.load(std::memory_order_acquire) == gtag &&
                         s.va.load(std::memory_order_relaxed) == guest_va, 1)) {
        return &s;
    }
    return nullptr;
}

/* Always called while holding g_mtx. Releases an ObjSlot and any inline VB/IB shadow buffer. */
static void slot_release_locked(uint32_t guest_va, uint32_t slot_idx) {
    if (is_valid_guest_com_va(guest_va)) {
        __atomic_store_n(reinterpret_cast<uint32_t *>(DW8_PTR(guest_va + 0x18u)), 0u, __ATOMIC_RELEASE);
    }
    if (slot_idx != 0u && slot_idx < kObjSlotCap) {
        std::lock_guard<std::recursive_mutex> slk(g_slot_stripes[slot_idx & (kSlotStripes - 1u)]);
        ObjSlot &s = g_obj_slots[slot_idx];
        s.tag.store(0u, std::memory_order_release);
        s.ptr.store(nullptr, std::memory_order_relaxed);
        s.va.store(0u, std::memory_order_relaxed);
        if (s.buf_shadow_va != 0u) {
            dw8_heap_free(s.buf_shadow_va);
        }
        s.buf_real_ptr      = nullptr;
        s.buf_shadow_va     = 0u;
        s.buf_shadow_cap    = 0u;
        s.buf_lock_va       = 0u;
        s.buf_linear_size   = 0u;
        s.buf_locked        = 0u;
        s.buf_ever_unlocked = 0u;
        g_slot_freelist[g_slot_free_cnt++] = static_cast<uint16_t>(slot_idx);
    }
    {
        std::lock_guard<std::mutex> elk(g_extra_locks_mtx);
        auto eit = g_extra_buf_locks.find(guest_va);
        if (eit != g_extra_buf_locks.end()) {
            for (const ExtraBufLock &el : eit->second) {
                if (el.shadow_va) dw8_heap_free(el.shadow_va);
            }
            g_extra_buf_lock_count.fetch_sub(static_cast<uint32_t>(eit->second.size()), std::memory_order_relaxed);
            g_extra_buf_locks.erase(eit);
        }
    }
}

/* Always called while holding g_mtx. Allocates an O(1) ObjSlot and writes tag at guest_va + 0x18. */
static uint32_t slot_bind_locked(uint32_t guest_va, const ObjEntry &e) {
    if (!is_valid_guest_com_va(guest_va) || !e.ptr) return 0u;
    if (ObjSlot *existing = lookup_slot(guest_va)) {
        uint32_t old_idx = static_cast<uint32_t>(existing - g_obj_slots);
        slot_release_locked(guest_va, old_idx);
    }
    uint32_t idx = 0u;
    if (g_slot_free_cnt > 0u) {
        idx = g_slot_freelist[--g_slot_free_cnt];
    } else if (g_slot_next < kObjSlotCap) {
        idx = g_slot_next++;
    } else {
        __atomic_store_n(reinterpret_cast<uint32_t *>(DW8_PTR(guest_va + 0x18u)), 0u, __ATOMIC_RELEASE);
        return 0u; /* >16,383 live objects: falls back transparently to g_guest_to_obj */
    }

    ObjSlot &s = g_obj_slots[idx];
    uint8_t gen = static_cast<uint8_t>(s.gen + 1u);
    s.gen               = gen;
    s.length_bytes      = e.length_bytes;
    s.format            = e.format;
    s.width             = e.width;
    s.height            = e.height;
    s.usage             = e.usage;
    s.kind              = static_cast<uint8_t>(e.kind);
    s.buf_locked        = 0u;
    s.buf_ever_unlocked = 0u;
    s.buf_real_ptr      = nullptr;
    s.buf_shadow_va     = 0u;
    s.buf_shadow_cap    = 0u;
    s.buf_lock_va       = 0u;
    s.buf_linear_size   = 0u;
    s.va.store(guest_va, std::memory_order_relaxed);
    s.ptr.store(e.ptr, std::memory_order_relaxed);

    uint32_t new_tag = kObjSlotMagicVal | (static_cast<uint32_t>(gen) << 16) | idx;
    s.tag.store(new_tag, std::memory_order_release);
    __atomic_store_n(reinterpret_cast<uint32_t *>(DW8_PTR(guest_va + 0x18u)), new_tag, __ATOMIC_RELEASE);
    return idx;
}

/* Always called while holding g_mtx. Removes guest_va from all lookup tables,
 * tears down any owned child surfaces (e.g. GetSurfaceLevel/GetCubeMapSurface),
 * and optionally cascades up to the parent container when a sub-object's Release() hits 0. */
static void evict_guest_obj_locked(uint32_t guest_va, bool cascade_parent,
                                   std::vector<uint32_t> &to_recycle) {
    auto it = g_guest_to_obj.find(guest_va);
    if (it == g_guest_to_obj.end()) return;

    IUnknown *u        = it->second.ptr;
    bool had_shadow    = it->second.has_shadow;
    uint32_t slot_idx  = it->second.slot_idx;
    uint32_t parent_va = it->second.parent_va;

    slot_release_locked(guest_va, slot_idx);
    if (u && u == static_cast<IUnknown *>(g_active_device.load(std::memory_order_relaxed))) {
        g_active_ext_dev.store(nullptr, std::memory_order_release);
        g_active_device_va.store(0u, std::memory_order_release);
        g_active_device.store(nullptr, std::memory_order_release);
    }
    if (u) {
        auto rit = g_real_to_guest.find(u);
        if (rit != g_real_to_guest.end() && rit->second == guest_va) {
            g_real_to_guest.erase(rit);
        }
    }
    g_guest_to_obj.erase(it);
    if (had_shadow) {
        free_shadows_for_object_locked(guest_va);
    }
    to_recycle.push_back(guest_va);

    if (parent_va != 0u) {
        auto pit = g_parent_children.find(parent_va);
        if (pit != g_parent_children.end()) {
            auto &vec = pit->second;
            vec.erase(std::remove(vec.begin(), vec.end(), guest_va), vec.end());
            if (vec.empty()) g_parent_children.erase(pit);
        }
    }

    auto cit = g_parent_children.find(guest_va);
    if (cit != g_parent_children.end()) {
        std::vector<uint32_t> children = std::move(cit->second);
        g_parent_children.erase(cit);
        for (uint32_t child_va : children) {
            evict_guest_obj_locked(child_va, false, to_recycle);
        }
    }

    if (cascade_parent && parent_va != 0u) {
        evict_guest_obj_locked(parent_va, false, to_recycle);
    }
}

static void register_child_locked(uint32_t parent_va, uint32_t child_va) {
    if (!parent_va || !child_va || parent_va == child_va) return;
    auto &vec = g_parent_children[parent_va];
    if (std::find(vec.begin(), vec.end(), child_va) == vec.end()) {
        vec.push_back(child_va);
    }
}

static void bind_existing_guest(uint32_t guest_va, IUnknown *ptr, dw8_d3d9_obj_kind_t kind,
                                uint32_t w = 0, uint32_t h = 0, uint32_t fmt = 0,
                                uint32_t len_bytes = 0, uint32_t focus_hwnd = 0,
                                uint32_t usage = 0) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    auto old_it = g_guest_to_obj.find(guest_va);
    if (old_it != g_guest_to_obj.end() && old_it->second.slot_idx != 0u) {
        slot_release_locked(guest_va, old_it->second.slot_idx);
    }
    ObjEntry e;
    e.ptr = ptr;
    e.kind = kind;
    e.width = w;
    e.height = h;
    e.format = fmt;
    e.length_bytes = len_bytes;
    e.usage = usage;
    e.guest_focus_hwnd = focus_hwnd;
    if (ptr) {
        e.slot_idx = slot_bind_locked(guest_va, e);
        g_real_to_guest[ptr] = guest_va;
    }
    g_guest_to_obj[guest_va] = e;
}

static uint32_t wrap_real_obj(IUnknown *ptr, dw8_d3d9_obj_kind_t kind,
                              uint32_t w = 0, uint32_t h = 0, uint32_t fmt = 0,
                              uint32_t len_bytes = 0, uint32_t focus_hwnd = 0,
                              uint32_t usage = 0, bool is_new = false,
                              uint32_t parent_va = 0, uint32_t depth = 0) {
    if (!ptr) return 0u;
    std::vector<uint32_t> evicted;
    uint32_t va = 0u;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_real_to_guest.find(ptr);
        if (it != g_real_to_guest.end()) {
            uint32_t existing_va = it->second;
            auto git = g_guest_to_obj.find(existing_va);
            bool parent_ok = (parent_va == 0u ||
                              (git != g_guest_to_obj.end() &&
                               (git->second.parent_va == 0u || git->second.parent_va == parent_va)));
            if (!is_new && git != g_guest_to_obj.end() &&
                git->second.ptr == ptr && git->second.kind == kind && parent_ok) {
                if (parent_va != 0u && git->second.parent_va == 0u) {
                    git->second.parent_va = parent_va;
                    register_child_locked(parent_va, existing_va);
                }
                return existing_va;
            }
            if (g_stale_evict_logs < 20u) {
                ++g_stale_evict_logs;
                std::fprintf(stderr,
                             "[d3d9/dxvk] evicting stale host ptr %p (old_va=0x%08X old_kind=%d new_kind=%d is_new=%d)\n",
                             static_cast<void *>(ptr), existing_va,
                             (git != g_guest_to_obj.end()) ? static_cast<int>(git->second.kind) : -1,
                             static_cast<int>(kind), is_new ? 1 : 0);
            }
            if (git != g_guest_to_obj.end()) {
                evict_guest_obj_locked(existing_va, false, evicted);
            }
            g_real_to_guest.erase(ptr);
        }
        va = dw8_d3d9_alloc_guest_obj(kind, w, h, fmt);
        if (va) {
            ObjEntry e;
            e.ptr = ptr;
            e.kind = kind;
            e.width = w;
            e.height = h;
            e.depth = depth;
            e.format = fmt;
            e.length_bytes = len_bytes;
            e.usage = usage;
            e.guest_focus_hwnd = focus_hwnd;
            e.parent_va = parent_va;
            e.slot_idx = slot_bind_locked(va, e);
            g_guest_to_obj[va] = e;
            g_real_to_guest[ptr] = va;
            if (parent_va != 0u) {
                register_child_locked(parent_va, va);
            }
        }
    }
    for (uint32_t eva : evicted) {
        dw8_d3d9_recycle_guest_obj(eva);
    }
    return va;
}

static inline uint32_t wrap_new_obj(IUnknown *ptr, dw8_d3d9_obj_kind_t kind,
                                    uint32_t w = 0, uint32_t h = 0, uint32_t fmt = 0,
                                    uint32_t len_bytes = 0, uint32_t focus_hwnd = 0,
                                    uint32_t usage = 0, uint32_t depth = 0) {
    return wrap_real_obj(ptr, kind, w, h, fmt, len_bytes, focus_hwnd, usage, true, 0u, depth);
}

template <typename T>
static inline T *lookup_as(uint32_t guest_va) {
    if (__builtin_expect(!guest_va, 0)) return nullptr;
    /* O(1) zero-lock active device fast path (only relevant for Device / IUnknown queries) */
    if constexpr (std::is_same_v<T, IDirect3DDevice9>) {
        if (__builtin_expect(guest_va == g_active_device_va.load(std::memory_order_acquire), 1)) {
            IDirect3DDevice9 *dev = g_active_device.load(std::memory_order_acquire);
            if (__builtin_expect(dev != nullptr, 1)) {
                return dev;
            }
        }
    } else if constexpr (std::is_same_v<T, IUnknown>) {
        if (guest_va == g_active_device_va.load(std::memory_order_acquire)) {
            IDirect3DDevice9 *dev = g_active_device.load(std::memory_order_acquire);
            if (dev != nullptr) {
                return static_cast<IUnknown *>(dev);
            }
        }
    }
    /* O(1) collision-free direct slot lookup via tag at guest_va + 0x18 */
    if (ObjSlot *s = lookup_slot(guest_va)) {
        IUnknown *p = s->ptr.load(std::memory_order_relaxed);
        if (__builtin_expect(p != nullptr, 1)) {
            return static_cast<T *>(p);
        }
    }
    /* Authoritative fallback if >16,383 objects are simultaneously live */
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    auto it = g_guest_to_obj.find(guest_va);
    if (it == g_guest_to_obj.end()) return nullptr;
    return static_cast<T *>(it->second.ptr);
}

static inline bool lookup_entry(uint32_t guest_va, ObjEntry *out) {
    if (__builtin_expect(!guest_va, 0)) return false;
    if (ObjSlot *s = lookup_slot(guest_va)) {
        IUnknown *p = s->ptr.load(std::memory_order_relaxed);
        if (__builtin_expect(p != nullptr && s->kind != DW8_D3D9_KIND_DEVICE, 1)) {
            if (out) {
                out->ptr              = p;
                out->kind             = static_cast<dw8_d3d9_obj_kind_t>(s->kind);
                out->length_bytes     = s->length_bytes;
                out->format           = s->format;
                out->width            = s->width;
                out->height           = s->height;
                out->usage            = s->usage;
                out->guest_focus_hwnd = 0u;
                out->slot_idx         = static_cast<uint32_t>(s - g_obj_slots);
            }
            return true;
        }
    }
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    auto it = g_guest_to_obj.find(guest_va);
    if (it == g_guest_to_obj.end()) return false;
    if (out) *out = it->second;
    return true;
}

static uint32_t ensure_shadow_buf(LockShadow &ls, uint32_t needed_bytes) {
    if (needed_bytes == 0) needed_bytes = 16u;
    if (ls.shadow_va == 0 || ls.shadow_cap < needed_bytes) {
        if (ls.shadow_va) {
            dw8_heap_free(ls.shadow_va);
            ls.shadow_va = 0;
            ls.shadow_cap = 0;
        }
        uint32_t va = dw8_heap_alloc(needed_bytes, 1);
        if (!va) return 0u;
        ls.shadow_va = va;
        ls.shadow_cap = needed_bytes;
    }
    return ls.shadow_va;
}

/* Always called while holding g_mtx. Registers lock_key for O(1) cleanup on release. */
static LockShadow &get_or_create_shadow_locked(uint32_t guest_obj, uint16_t subres_key) {
    uint64_t key = make_lock_key(guest_obj, subres_key);
    auto [it, inserted] = g_shadows.try_emplace(key);
    if (inserted) {
        g_obj_shadow_keys[guest_obj].push_back(key);
        auto oit = g_guest_to_obj.find(guest_obj);
        if (oit != g_guest_to_obj.end()) {
            oit->second.has_shadow = true;
        }
    }
    return it->second;
}

/* Always called while holding g_mtx. Strictly O(k) in shadows owned by guest_obj (never scans g_shadows). */
static void free_shadows_for_object_locked(uint32_t guest_obj) {
    auto sit = g_obj_shadow_keys.find(guest_obj);
    if (sit == g_obj_shadow_keys.end()) return;
    for (uint64_t key : sit->second) {
        auto it = g_shadows.find(key);
        if (it != g_shadows.end()) {
            if (it->second.shadow_va) {
                dw8_heap_free(it->second.shadow_va);
            }
            g_shadows.erase(it);
        }
    }
    g_obj_shadow_keys.erase(sit);
}

/* Compute memory rows & byte width of a locked 2D rect for both block-compressed and linear D3DFORMATs. */
static void calc_surface_lock_layout(D3DFORMAT fmt, uint32_t lw, uint32_t lh,
                                     uint32_t *out_rows, uint32_t *out_row_bytes) {
    if (lw == 0) lw = 1;
    if (lh == 0) lh = 1;

    switch (static_cast<uint32_t>(fmt)) {
        /* 4x4 block compressed, 8 bytes/block */
        case D3DFMT_DXT1:
        case MAKEFOURCC('A', 'T', 'I', '1'):
            *out_rows = std::max(1u, (lh + 3u) / 4u);
            *out_row_bytes = std::max(1u, (lw + 3u) / 4u) * 8u;
            return;
        /* 4x4 block compressed, 16 bytes/block */
        case D3DFMT_DXT2:
        case D3DFMT_DXT3:
        case D3DFMT_DXT4:
        case D3DFMT_DXT5:
        case MAKEFOURCC('A', 'T', 'I', '2'):
            *out_rows = std::max(1u, (lh + 3u) / 4u);
            *out_row_bytes = std::max(1u, (lw + 3u) / 4u) * 16u;
            return;
        /* 1 byte/pixel */
        case D3DFMT_R3G3B2:
        case D3DFMT_A8:
        case D3DFMT_P8:
        case D3DFMT_L8:
        case D3DFMT_A4L4:
            *out_rows = lh;
            *out_row_bytes = lw * 1u;
            return;
        /* 2 bytes/pixel */
        case D3DFMT_R5G6B5:
        case D3DFMT_X1R5G5B5:
        case D3DFMT_A1R5G5B5:
        case D3DFMT_A4R4G4B4:
        case D3DFMT_A8R3G3B2:
        case D3DFMT_X4R4G4B4:
        case D3DFMT_A8P8:
        case D3DFMT_A8L8:
        case D3DFMT_V8U8:
        case D3DFMT_L6V5U5:
        case D3DFMT_R16F:
        case D3DFMT_L16:
        case D3DFMT_D16:
        case D3DFMT_D16_LOCKABLE:
        case D3DFMT_D15S1:
        case D3DFMT_YUY2:
        case D3DFMT_UYVY:
            *out_rows = lh;
            *out_row_bytes = lw * 2u;
            return;
        /* 3 bytes/pixel */
        case D3DFMT_R8G8B8:
            *out_rows = lh;
            *out_row_bytes = lw * 3u;
            return;
        /* 8 bytes/pixel */
        case D3DFMT_A16B16G16R16:
        case D3DFMT_Q16W16V16U16:
        case D3DFMT_A16B16G16R16F:
        case D3DFMT_G32R32F:
            *out_rows = lh;
            *out_row_bytes = lw * 8u;
            return;
        /* 16 bytes/pixel */
        case D3DFMT_A32B32G32R32F:
            *out_rows = lh;
            *out_row_bytes = lw * 16u;
            return;
        /* 4 bytes/pixel (A8R8G8B8, X8R8G8B8, A8B8G8R8, X8B8G8R8, R32F, G16R16F, D24S8, etc.) */
        default:
            *out_rows = lh;
            *out_row_bytes = lw * 4u;
            return;
    }
}

static HWND resolve_guest_hwnd(uint32_t guest_hwnd, uint32_t fallback_hwnd = 0) {
    void *native = nullptr;
    if (guest_hwnd) native = dw8_host_get_native_window(guest_hwnd);
    if (!native && fallback_hwnd) native = dw8_host_get_native_window(fallback_hwnd);
    if (!native) native = dw8_host_get_native_window(0u);
    return reinterpret_cast<HWND>(native);
}

/* Marshal 56-byte 32-bit guest D3DPRESENT_PARAMETERS -> 64-bit host D3DPRESENT_PARAMETERS */
static void read_guest_pp(uint32_t pp_va, uint32_t focus_hwnd, D3DPRESENT_PARAMETERS *out_pp, uint32_t *out_guest_dev_hwnd) {
    std::memset(out_pp, 0, sizeof(*out_pp));
    uint32_t g_dev_hwnd = rd32(pp_va + 0x1C);
    if (out_guest_dev_hwnd) *out_guest_dev_hwnd = g_dev_hwnd;

    out_pp->BackBufferWidth            = rd32(pp_va + 0x00);
    out_pp->BackBufferHeight           = rd32(pp_va + 0x04);
    out_pp->BackBufferFormat           = static_cast<D3DFORMAT>(rd32(pp_va + 0x08));
    out_pp->BackBufferCount            = rd32(pp_va + 0x0C);
    out_pp->MultiSampleType            = static_cast<D3DMULTISAMPLE_TYPE>(rd32(pp_va + 0x10));
    out_pp->MultiSampleQuality         = rd32(pp_va + 0x14);
    out_pp->SwapEffect                 = static_cast<D3DSWAPEFFECT>(rd32(pp_va + 0x18));
    out_pp->hDeviceWindow              = resolve_guest_hwnd(g_dev_hwnd, focus_hwnd);
    out_pp->Windowed                   = static_cast<BOOL>(rd32(pp_va + 0x20));
    out_pp->EnableAutoDepthStencil     = static_cast<BOOL>(rd32(pp_va + 0x24));
    out_pp->AutoDepthStencilFormat     = static_cast<D3DFORMAT>(rd32(pp_va + 0x28));
    out_pp->Flags                      = rd32(pp_va + 0x2C);
    out_pp->FullScreen_RefreshRateInHz = rd32(pp_va + 0x30);
    out_pp->PresentationInterval       = rd32(pp_va + 0x34);

    /* Optional env override to force windowed mode for headless/desktop debugging */
    const char *force_win = std::getenv("DW8_FORCE_WINDOWED");
    if (force_win && force_win[0] == '1') {
        out_pp->Windowed = TRUE;
        out_pp->FullScreen_RefreshRateInHz = 0;
    }
    if (out_pp->Windowed) {
        out_pp->FullScreen_RefreshRateInHz = 0;
    }
}

static void write_guest_pp(uint32_t pp_va, const D3DPRESENT_PARAMETERS &pp, uint32_t guest_dev_hwnd) {
    wr32(pp_va + 0x00, pp.BackBufferWidth);
    wr32(pp_va + 0x04, pp.BackBufferHeight);
    wr32(pp_va + 0x08, static_cast<uint32_t>(pp.BackBufferFormat));
    wr32(pp_va + 0x0C, pp.BackBufferCount);
    wr32(pp_va + 0x10, static_cast<uint32_t>(pp.MultiSampleType));
    wr32(pp_va + 0x14, pp.MultiSampleQuality);
    wr32(pp_va + 0x18, static_cast<uint32_t>(pp.SwapEffect));
    wr32(pp_va + 0x1C, guest_dev_hwnd);
    wr32(pp_va + 0x20, static_cast<uint32_t>(pp.Windowed));
    wr32(pp_va + 0x24, static_cast<uint32_t>(pp.EnableAutoDepthStencil));
    wr32(pp_va + 0x28, static_cast<uint32_t>(pp.AutoDepthStencilFormat));
    wr32(pp_va + 0x2C, pp.Flags);
    wr32(pp_va + 0x30, pp.FullScreen_RefreshRateInHz);
    wr32(pp_va + 0x34, pp.PresentationInterval);
}

static void write_guest_adapter_id(uint32_t id_va, const D3DADAPTER_IDENTIFIER9 &id) {
    uint8_t *dst = static_cast<uint8_t *>(DW8_PTR(id_va));
    std::memset(dst, 0, 1100);
    std::memcpy(dst + 0,    id.Driver, 512);
    std::memcpy(dst + 512,  id.Description, 512);
    std::memcpy(dst + 1024, id.DeviceName, 32);
    wr32(id_va + 1056, id.DriverVersion.LowPart);
    wr32(id_va + 1060, static_cast<uint32_t>(id.DriverVersion.HighPart));
    wr32(id_va + 1064, id.VendorId);
    wr32(id_va + 1068, id.DeviceId);
    wr32(id_va + 1072, id.SubSysId);
    wr32(id_va + 1076, id.Revision);
    std::memcpy(dst + 1080, &id.DeviceIdentifier, 16);
    wr32(id_va + 1096, id.WHQLLevel);
}

static uint32_t bridge_lock_2d(uint32_t guest_obj, uint16_t subres_key,
                               const D3DSURFACE_DESC &desc,
                               const D3DLOCKED_RECT &real_lr,
                               const RECT *rect, DWORD flags,
                               uint32_t guest_lr_va) {
    uint32_t lw = desc.Width;
    uint32_t lh = desc.Height;
    bool has_subrect = false;
    if (rect) {
        int32_t rw = rect->right - rect->left;
        int32_t rh = rect->bottom - rect->top;
        lw = rw > 0 ? static_cast<uint32_t>(rw) : 1u;
        lh = rh > 0 ? static_cast<uint32_t>(rh) : 1u;
        has_subrect = true;
    }

    uint32_t rows = 1, row_bytes = 4;
    calc_surface_lock_layout(desc.Format, lw, lh, &rows, &row_bytes);

    uint32_t pitch = real_lr.Pitch > 0 ? static_cast<uint32_t>(real_lr.Pitch) : row_bytes;
    uint32_t copy_row = std::min(row_bytes, pitch);
    uint64_t total_sz64 = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(rows);
    if (total_sz64 == 0) total_sz64 = 16;
    if (total_sz64 > 256ULL * 1024ULL * 1024ULL) total_sz64 = 256ULL * 1024ULL * 1024ULL;
    uint32_t total_sz = static_cast<uint32_t>(total_sz64);

    uint32_t sva = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        LockShadow &ls = get_or_create_shadow_locked(guest_obj, subres_key);
        sva = ensure_shadow_buf(ls, total_sz);
        if (!sva) {
            return hr_u32(E_OUTOFMEMORY);
        }

        ls.real_ptr = real_lr.pBits;
        ls.pitch = pitch;
        ls.rows = rows;
        ls.copy_row_bytes = copy_row;
        ls.linear_size = 0;
        ls.flags = flags;
        ls.has_subrect = has_subrect;
        ls.locked = true;
    }

    if (real_lr.pBits && !(flags & D3DLOCK_DISCARD)) {
        uint8_t *dst = static_cast<uint8_t *>(DW8_PTR(sva));
        const uint8_t *src = static_cast<const uint8_t *>(real_lr.pBits);
        if (!has_subrect) {
            std::memcpy(dst, src, total_sz);
        } else {
            for (uint32_t r = 0; r < rows; ++r) {
                std::memcpy(dst + static_cast<size_t>(r) * pitch,
                            src + static_cast<size_t>(r) * pitch,
                            copy_row);
            }
        }
    } else if (flags & D3DLOCK_DISCARD) {
        /* Avoid uploading stale guest shadow bytes for unwritten texels/padding */
        std::memset(DW8_PTR(sva), 0, total_sz);
    }

    if (guest_lr_va) {
        wr32(guest_lr_va + 0, pitch);
        wr32(guest_lr_va + 4, sva);
    }
    return hr_u32(D3D_OK);
}

static void bridge_unlock_2d_commit(uint32_t guest_obj, uint16_t subres_key) {
    void    *real_ptr = nullptr;
    uint32_t shadow_va = 0;
    uint32_t pitch = 0;
    uint32_t rows = 0;
    uint32_t copy_row_bytes = 0;
    bool     has_subrect = false;
    bool     do_copy = false;
    uint32_t glyph_tex_va = 0;
    uint32_t glyph_w = 0;
    uint32_t glyph_h = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_shadows.find(make_lock_key(guest_obj, subres_key));
        if (it == g_shadows.end()) return;
        LockShadow &ls = it->second;
        if (ls.locked) {
            if (!(ls.flags & D3DLOCK_READONLY) && ls.real_ptr && ls.shadow_va && ls.rows > 0) {
                real_ptr       = ls.real_ptr;
                shadow_va      = ls.shadow_va;
                pitch          = ls.pitch;
                rows           = ls.rows;
                copy_row_bytes = ls.copy_row_bytes;
                has_subrect    = ls.has_subrect;
                do_copy        = true;
                if (subres_key == 0u && !has_subrect) {
                    auto oit = g_guest_to_obj.find(guest_obj);
                    if (oit != g_guest_to_obj.end()) {
                        if (oit->second.kind == DW8_D3D9_KIND_TEXTURE &&
                            oit->second.format == static_cast<uint32_t>(D3DFMT_A8R8G8B8) &&
                            oit->second.width > 0u && oit->second.width <= 128u &&
                            oit->second.height > 0u && oit->second.height <= 64u) {
                            glyph_tex_va = guest_obj;
                            glyph_w      = oit->second.width;
                            glyph_h      = oit->second.height;
                        } else if (oit->second.kind == DW8_D3D9_KIND_SURFACE &&
                                   oit->second.parent_va != 0u &&
                                   oit->second.format == static_cast<uint32_t>(D3DFMT_A8R8G8B8)) {
                            auto pit = g_guest_to_obj.find(oit->second.parent_va);
                            if (pit != g_guest_to_obj.end() &&
                                pit->second.kind == DW8_D3D9_KIND_TEXTURE &&
                                pit->second.format == static_cast<uint32_t>(D3DFMT_A8R8G8B8) &&
                                oit->second.width == pit->second.width &&
                                oit->second.height == pit->second.height &&
                                pit->second.width > 0u && pit->second.width <= 128u &&
                                pit->second.height > 0u && pit->second.height <= 64u) {
                                glyph_tex_va = oit->second.parent_va;
                                glyph_w      = pit->second.width;
                                glyph_h      = pit->second.height;
                            }
                        }
                    }
                }
            }
            ls.locked = false;
            ls.real_ptr = nullptr;
        }
    }
    if (do_copy) {
        if (glyph_tex_va != 0u && is_valid_guest_com_va(glyph_tex_va)) {
            int spr = dw8_rp6_identify_pack7_tex(glyph_w, glyph_h, pitch, DW8_PTR(shadow_va));
            __atomic_store_n(reinterpret_cast<uint32_t *>(DW8_PTR(glyph_tex_va + 0x1Cu)),
                             static_cast<uint32_t>(static_cast<int32_t>(spr)),
                             __ATOMIC_RELEASE);
        }
        uint8_t *dst = static_cast<uint8_t *>(real_ptr);
        const uint8_t *src = static_cast<const uint8_t *>(DW8_PTR(shadow_va));
        if (!has_subrect) {
            std::memcpy(dst, src, static_cast<size_t>(pitch) * rows);
        } else {
            for (uint32_t r = 0; r < rows; ++r) {
                std::memcpy(dst + static_cast<size_t>(r) * pitch,
                            src + static_cast<size_t>(r) * pitch,
                            copy_row_bytes);
            }
        }
    }
}

static uint32_t bridge_lock_3d(uint32_t guest_obj, uint16_t subres_key,
                               const D3DVOLUME_DESC &desc,
                               const D3DLOCKED_BOX &real_lb,
                               const D3DBOX *box, DWORD flags,
                               uint32_t guest_lb_va) {
    uint32_t lw = desc.Width;
    uint32_t lh = desc.Height;
    uint32_t ld = desc.Depth;
    bool has_subbox = false;
    if (box) {
        lw = (box->Right > box->Left) ? (box->Right - box->Left) : 1u;
        lh = (box->Bottom > box->Top) ? (box->Bottom - box->Top) : 1u;
        ld = (box->Back > box->Front) ? (box->Back - box->Front) : 1u;
        has_subbox = true;
    }

    uint32_t rows = 1, row_bytes = 4;
    calc_surface_lock_layout(desc.Format, lw, lh, &rows, &row_bytes);

    uint32_t row_pitch = real_lb.RowPitch > 0 ? static_cast<uint32_t>(real_lb.RowPitch) : row_bytes;
    uint64_t min_slice64 = static_cast<uint64_t>(row_pitch) * static_cast<uint64_t>(rows);
    uint32_t slice_pitch = (real_lb.SlicePitch > 0 && static_cast<uint64_t>(real_lb.SlicePitch) >= min_slice64)
        ? static_cast<uint32_t>(real_lb.SlicePitch)
        : static_cast<uint32_t>(std::min<uint64_t>(min_slice64, 256ULL * 1024ULL * 1024ULL));
    uint32_t slices = std::max(1u, ld);
    uint32_t copy_row = std::min(row_bytes, row_pitch);
    uint64_t total_sz64 = static_cast<uint64_t>(slice_pitch) * static_cast<uint64_t>(slices);
    if (total_sz64 == 0) total_sz64 = 16;
    if (total_sz64 > 256ULL * 1024ULL * 1024ULL) total_sz64 = 256ULL * 1024ULL * 1024ULL;
    uint32_t total_sz = static_cast<uint32_t>(total_sz64);

    uint32_t sva = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        LockShadow &ls = get_or_create_shadow_locked(guest_obj, subres_key);
        sva = ensure_shadow_buf(ls, total_sz);
        if (!sva) {
            return hr_u32(E_OUTOFMEMORY);
        }

        ls.real_ptr = real_lb.pBits;
        ls.pitch = row_pitch;
        ls.rows = rows;
        ls.slice_pitch = slice_pitch;
        ls.slices = slices;
        ls.copy_row_bytes = copy_row;
        ls.linear_size = 0;
        ls.flags = flags;
        ls.has_subrect = has_subbox;
        ls.locked = true;
    }

    if (real_lb.pBits && !(flags & D3DLOCK_DISCARD)) {
        uint8_t *dst = static_cast<uint8_t *>(DW8_PTR(sva));
        const uint8_t *src = static_cast<const uint8_t *>(real_lb.pBits);
        if (!has_subbox) {
            std::memcpy(dst, src, total_sz);
        } else {
            for (uint32_t z = 0; z < slices; ++z) {
                size_t z_off = static_cast<size_t>(z) * slice_pitch;
                for (uint32_t r = 0; r < rows; ++r) {
                    size_t off = z_off + static_cast<size_t>(r) * row_pitch;
                    std::memcpy(dst + off, src + off, copy_row);
                }
            }
        }
    } else if (flags & D3DLOCK_DISCARD) {
        std::memset(DW8_PTR(sva), 0, total_sz);
    }

    if (guest_lb_va) {
        wr32(guest_lb_va + 0, row_pitch);
        wr32(guest_lb_va + 4, slice_pitch);
        wr32(guest_lb_va + 8, sva);
    }
    return hr_u32(D3D_OK);
}

static void bridge_unlock_3d_commit(uint32_t guest_obj, uint16_t subres_key) {
    void    *real_ptr = nullptr;
    uint32_t shadow_va = 0;
    uint32_t row_pitch = 0;
    uint32_t rows = 0;
    uint32_t slice_pitch = 0;
    uint32_t slices = 0;
    uint32_t copy_row_bytes = 0;
    bool     has_subbox = false;
    bool     do_copy = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_shadows.find(make_lock_key(guest_obj, subres_key));
        if (it == g_shadows.end()) return;
        LockShadow &ls = it->second;
        if (ls.locked) {
            if (!(ls.flags & D3DLOCK_READONLY) && ls.real_ptr && ls.shadow_va &&
                ls.rows > 0 && ls.slices > 0) {
                real_ptr       = ls.real_ptr;
                shadow_va      = ls.shadow_va;
                row_pitch      = ls.pitch;
                rows           = ls.rows;
                slice_pitch    = ls.slice_pitch;
                slices         = ls.slices;
                copy_row_bytes = ls.copy_row_bytes;
                has_subbox     = ls.has_subrect;
                do_copy        = true;
            }
            ls.locked = false;
            ls.real_ptr = nullptr;
        }
    }
    if (do_copy) {
        uint8_t *dst = static_cast<uint8_t *>(real_ptr);
        const uint8_t *src = static_cast<const uint8_t *>(DW8_PTR(shadow_va));
        if (!has_subbox) {
            std::memcpy(dst, src, static_cast<size_t>(slice_pitch) * slices);
        } else {
            for (uint32_t z = 0; z < slices; ++z) {
                size_t z_off = static_cast<size_t>(z) * slice_pitch;
                for (uint32_t r = 0; r < rows; ++r) {
                    size_t off = z_off + static_cast<size_t>(r) * row_pitch;
                    std::memcpy(dst + off, src + off, copy_row_bytes);
                }
            }
        }
    }
}

static void dump_backbuffer_to_ppm(IDirect3DDevice9 *dev, uint32_t frame_num, const std::string &path) {
    if (!dev || path.empty()) return;

    IDirect3DSurface9 *bb = nullptr;
    HRESULT hr = dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb) {
        std::fprintf(stderr, "[d3d9/dxvk] Frame dump #%u: GetBackBuffer failed (hr=0x%08X)\n",
                     frame_num, hr_u32(hr));
        return;
    }

    D3DSURFACE_DESC desc{};
    bb->GetDesc(&desc);

    IDirect3DSurface9 *resolved = nullptr;
    IDirect3DSurface9 *src_surf = bb;
    if (desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
        hr = dev->CreateRenderTarget(desc.Width, desc.Height, desc.Format,
                                     D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, nullptr);
        if (SUCCEEDED(hr) && resolved) {
            if (SUCCEEDED(dev->StretchRect(bb, nullptr, resolved, nullptr, D3DTEXF_NONE))) {
                src_surf = resolved;
            }
        }
    }

    /* Y700 golden-frame reference scaling: output exact 3040x1904 P6 PPM via GPU StretchRect
     * unless DW8_DXVK_KEEP_GUEST_SIZE=1 is explicitly requested. */
    IDirect3DSurface9 *scaled_rt = nullptr;
    const char *keep_sz = std::getenv("DW8_DXVK_KEEP_GUEST_SIZE");
    const bool keep_guest = (keep_sz && keep_sz[0] == '1');
    if (!keep_guest && (desc.Width != 3040u || desc.Height != 1904u)) {
        hr = dev->CreateRenderTarget(3040u, 1904u, D3DFMT_A8R8G8B8,
                                     D3DMULTISAMPLE_NONE, 0, FALSE, &scaled_rt, nullptr);
        if (SUCCEEDED(hr) && scaled_rt) {
            if (SUCCEEDED(dev->StretchRect(src_surf, nullptr, scaled_rt, nullptr, D3DTEXF_LINEAR))) {
                src_surf = scaled_rt;
                desc.Width = 3040u;
                desc.Height = 1904u;
                desc.Format = D3DFMT_A8R8G8B8;
            } else {
                scaled_rt->Release();
                scaled_rt = nullptr;
            }
        }
    }

    IDirect3DSurface9 *sys_surf = nullptr;
    hr = dev->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format,
                                          D3DPOOL_SYSTEMMEM, &sys_surf, nullptr);
    if (FAILED(hr) || !sys_surf) {
        std::fprintf(stderr, "[d3d9/dxvk] Frame dump #%u: CreateOffscreenPlainSurface failed (hr=0x%08X)\n",
                     frame_num, hr_u32(hr));
        if (scaled_rt) scaled_rt->Release();
        if (resolved) resolved->Release();
        bb->Release();
        return;
    }

    hr = dev->GetRenderTargetData(src_surf, sys_surf);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[d3d9/dxvk] Frame dump #%u: GetRenderTargetData failed (hr=0x%08X)\n",
                     frame_num, hr_u32(hr));
        sys_surf->Release();
        if (scaled_rt) scaled_rt->Release();
        if (resolved) resolved->Release();
        bb->Release();
        return;
    }

    D3DLOCKED_RECT lr{};
    hr = sys_surf->LockRect(&lr, nullptr, D3DLOCK_READONLY);
    if (SUCCEEDED(hr) && lr.pBits) {
        FILE *fp = std::fopen(path.c_str(), "wb");
        if (fp) {
            std::fprintf(fp, "P6\n%u %u\n255\n", desc.Width, desc.Height);
            std::vector<uint8_t> row_rgb(static_cast<size_t>(desc.Width) * 3u);
            const uint8_t *base = static_cast<const uint8_t *>(lr.pBits);
            bool is_rgba = (desc.Format == D3DFMT_A8B8G8R8 || desc.Format == D3DFMT_X8B8G8R8);
            bool is_565  = (desc.Format == D3DFMT_R5G6B5);
            for (uint32_t y = 0; y < desc.Height; ++y) {
                const uint8_t *row = base + static_cast<size_t>(y) * static_cast<size_t>(lr.Pitch);
                if (is_565) {
                    const uint16_t *p16 = reinterpret_cast<const uint16_t *>(row);
                    for (uint32_t x = 0; x < desc.Width; ++x) {
                        uint16_t v = p16[x];
                        row_rgb[x * 3 + 0] = static_cast<uint8_t>(((v >> 11) & 0x1F) * 255 / 31);
                        row_rgb[x * 3 + 1] = static_cast<uint8_t>(((v >> 5) & 0x3F) * 255 / 63);
                        row_rgb[x * 3 + 2] = static_cast<uint8_t>((v & 0x1F) * 255 / 31);
                    }
                } else if (is_rgba) {
                    for (uint32_t x = 0; x < desc.Width; ++x) {
                        row_rgb[x * 3 + 0] = row[x * 4 + 0];
                        row_rgb[x * 3 + 1] = row[x * 4 + 1];
                        row_rgb[x * 3 + 2] = row[x * 4 + 2];
                    }
                } else {
                    /* D3DFMT_A8R8G8B8 / D3DFMT_X8R8G8B8 (little-endian BGRA) */
                    for (uint32_t x = 0; x < desc.Width; ++x) {
                        row_rgb[x * 3 + 0] = row[x * 4 + 2];
                        row_rgb[x * 3 + 1] = row[x * 4 + 1];
                        row_rgb[x * 3 + 2] = row[x * 4 + 0];
                    }
                }
                std::fwrite(row_rgb.data(), 1, row_rgb.size(), fp);
            }
            std::fclose(fp);
            std::fprintf(stderr, "[d3d9/dxvk] Dumped frame #%u (%ux%u, fmt=%u) to %s\n",
                         frame_num, desc.Width, desc.Height, static_cast<uint32_t>(desc.Format), path.c_str());
        } else {
            std::fprintf(stderr, "[d3d9/dxvk] Frame dump #%u: failed to open %s\n", frame_num, path.c_str());
        }
        sys_surf->UnlockRect();
    }

    sys_surf->Release();
    if (scaled_rt) scaled_rt->Release();
    if (resolved) resolved->Release();
    bb->Release();
}

#if !defined(_WIN32) && !defined(__ANDROID__)
static pid_t g_dxvk_xvfb_pid = -1;

static void stop_headless_xvfb(void) {
    if (g_dxvk_xvfb_pid > 0) {
        kill(g_dxvk_xvfb_pid, SIGTERM);
        waitpid(g_dxvk_xvfb_pid, nullptr, 0);
        g_dxvk_xvfb_pid = -1;
    }
}

static void ensure_x11_wsi_for_dxvk(void) {
    const char *vd = std::getenv("SDL_VIDEODRIVER");
    const char *disp = std::getenv("DISPLAY");
    void *sdl = dlopen("libSDL2-2.0.so.0", RTLD_LAZY);
    if (!sdl) return;

    using PfnGetDriver = const char *(*)(void);
    auto pfn_drv = reinterpret_cast<PfnGetDriver>(dlsym(sdl, "SDL_GetCurrentVideoDriver"));
    const char *cur_drv = pfn_drv ? pfn_drv() : nullptr;

    const bool is_dummy_env = (vd && std::strcmp(vd, "dummy") == 0);
    const bool is_dummy_cur = (cur_drv && std::strcmp(cur_drv, "dummy") == 0);
    if (cur_drv && !is_dummy_cur && !is_dummy_env) {
        return;
    }

    if (!disp || !disp[0]) {
        for (int d = 96; d <= 110; ++d) {
            char sock[64];
            std::snprintf(sock, sizeof(sock), "/tmp/.X11-unix/X%d", d);
            struct stat st{};
            if (stat(sock, &st) == 0) continue;

            char dstr[16];
            std::snprintf(dstr, sizeof(dstr), ":%d", d);
            pid_t pid = fork();
            if (pid == 0) {
                execlp("Xvfb", "Xvfb", dstr, "-screen", "0", "3040x1904x24", "-nolisten", "tcp", nullptr);
                _exit(127);
            }
            if (pid > 0) {
                g_dxvk_xvfb_pid = pid;
                std::atexit(stop_headless_xvfb);
                for (int t = 0; t < 150; ++t) {
                    if (stat(sock, &st) == 0) break;
                    usleep(10000);
                }
                setenv("DISPLAY", dstr, 1);
                break;
            }
        }
    }

    if (dw8_sdl_shutdown) dw8_sdl_shutdown();
    setenv("SDL_VIDEODRIVER", "x11", 1);
    if (dw8_sdl_create_window) {
        dw8_sdl_create_window(0x00200010u, 3040, 1904, "Dynasty Warriors 8 (dw8-recomp)");
    }
}
#endif

} /* anonymous namespace */

extern "C" {

int dw8_dxvk_is_active(void) {
    return g_backend_active.load(std::memory_order_acquire) ? 1 : 0;
}

void dw8_dxvk_wait_idle_for_surface_loss(void) {
    if (!g_backend_active.load(std::memory_order_acquire)) {
        return;
    }
    IDirect3DDevice9 *dev = g_active_device.load(std::memory_order_acquire);
    if (!dev) {
        return;
    }
    /* Avoid blocking UI thread on D3D9DeviceLock if Present() is still in flight */
    for (int w = 0; w < 50 && g_in_present.load(std::memory_order_acquire) != 0u; ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (g_in_present.load(std::memory_order_acquire) != 0u) {
        return;
    }
    IDirect3DQuery9 *ev = nullptr;
    if (SUCCEEDED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &ev)) && ev) {
        ev->Issue(D3DISSUE_END);
        BOOL signaled = FALSE;
        for (int i = 0; i < 250; ++i) {
            HRESULT hr = ev->GetData(&signaled, sizeof(signaled), D3DGETDATA_FLUSH);
            if (hr == S_OK || FAILED(hr)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        ev->Release();
    }
}

void dw8_dxvk_notify_surface_changed(uint32_t generation) {
    if (generation == 0u) {
#ifdef __ANDROID__
        if (dw8_android_get_surface_generation) {
            generation = dw8_android_get_surface_generation();
        }
#endif
    }
    g_android_surface_gen.store(generation, std::memory_order_release);
}

void dw8_dxvk_shutdown(void) {
    leave_render_frame_gate(false);
    g_render_thread_token.store(0u, std::memory_order_release);
    g_bg_streaming_dirty.store(false, std::memory_order_release);
    std::vector<IUnknown *> rel_resources;
    std::vector<IUnknown *> rel_devices;
    std::vector<IUnknown *> rel_d3d9;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        g_backend_active.store(false, std::memory_order_release);
        g_active_ext_dev.store(nullptr, std::memory_order_release);
        g_active_device.store(nullptr, std::memory_order_release);
        g_active_device_va.store(0u, std::memory_order_release);
        g_has_dump_frames.store(false, std::memory_order_release);
        g_in_present.store(0u, std::memory_order_release);
        g_android_surface_gen.store(0u, std::memory_order_release);

        rel_resources.reserve(g_guest_to_obj.size());
        for (const auto &kv : g_guest_to_obj) {
            IUnknown *u = kv.second.ptr;
            if (!u) continue;
            if (kv.second.kind == DW8_D3D9_KIND_D3D9) {
                rel_d3d9.push_back(u);
            } else if (kv.second.kind == DW8_D3D9_KIND_DEVICE) {
                rel_devices.push_back(u);
            } else {
                rel_resources.push_back(u);
            }
        }

        for (auto &skv : g_shadows) {
            if (skv.second.shadow_va) {
                dw8_heap_free(skv.second.shadow_va);
                skv.second.shadow_va = 0u;
            }
        }
        for (uint32_t i = 0; i < kObjSlotCap; ++i) {
            ObjSlot &s = g_obj_slots[i];
            if (s.buf_shadow_va != 0u) {
                dw8_heap_free(s.buf_shadow_va);
            }
            s.tag.store(0u, std::memory_order_relaxed);
            s.va.store(0u, std::memory_order_relaxed);
            s.ptr.store(nullptr, std::memory_order_relaxed);
            s.length_bytes      = 0u;
            s.format            = 0u;
            s.width             = 0u;
            s.height            = 0u;
            s.usage             = 0u;
            s.kind              = 0u;
            s.gen               = 0u;
            s.buf_locked        = 0u;
            s.buf_ever_unlocked = 0u;
            s.buf_real_ptr      = nullptr;
            s.buf_shadow_va     = 0u;
            s.buf_shadow_cap    = 0u;
            s.buf_lock_va       = 0u;
            s.buf_linear_size   = 0u;
        }
        std::memset(g_slot_freelist, 0, sizeof(g_slot_freelist));
        g_slot_free_cnt    = 0u;
        g_slot_next        = 1u;
        g_stale_evict_logs = 0u;

        {
            std::lock_guard<std::mutex> elk(g_extra_locks_mtx);
            for (const auto &ekv : g_extra_buf_locks) {
                for (const ExtraBufLock &el : ekv.second) {
                    if (el.shadow_va) dw8_heap_free(el.shadow_va);
                }
            }
            g_extra_buf_locks.clear();
            g_extra_buf_lock_count.store(0u, std::memory_order_release);
        }
        g_guest_to_obj.clear();
        g_real_to_guest.clear();
        g_shadows.clear();
        g_obj_shadow_keys.clear();
        g_parent_children.clear();
        g_dump_frames.clear();
    }

    for (IUnknown *u : rel_resources) u->Release();
    for (IUnknown *u : rel_devices)   u->Release();
    for (IUnknown *u : rel_d3d9)      u->Release();
#if !defined(_WIN32) && !defined(__ANDROID__)
    stop_headless_xvfb();
#endif
}

void dw8_dxvk_set_dump_frame(uint32_t frame_num, const char *ppm_path) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    g_dump_frames.clear();
    if (frame_num > 0 && ppm_path && ppm_path[0]) {
        g_dump_frames.push_back({ frame_num, ppm_path });
    }
    g_has_dump_frames.store(!g_dump_frames.empty(), std::memory_order_release);
}

void dw8_dxvk_add_dump_frame(uint32_t frame_num, const char *ppm_path) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    if (frame_num > 0 && ppm_path && ppm_path[0] && g_dump_frames.size() < 32) {
        g_dump_frames.push_back({ frame_num, ppm_path });
    }
    g_has_dump_frames.store(!g_dump_frames.empty(), std::memory_order_release);
}

uint32_t dw8_dxvk_addref(uint32_t guest_obj) {
    IUnknown *u = lookup_as<IUnknown>(guest_obj);
    if (!u) return 2u;
    return static_cast<uint32_t>(u->AddRef());
}

uint32_t dw8_dxvk_release(uint32_t guest_obj) {
    std::vector<uint32_t> to_recycle;
    ULONG rc = 1u;
    const bool is_active_dev = (guest_obj != 0u && guest_obj == g_active_device_va.load(std::memory_order_acquire));
    DxvkDeviceLockGuard dev_lock(!is_active_dev);
    {
        /* Hold g_dxvk_scene_mtx -> g_mtx across Release() + map eviction so background
         * streaming resource Release()/Destroy cannot race with DXVK's CS/Render threads
         * or cause an IUnknown* ABA collision in g_real_to_guest. */
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_guest_to_obj.find(guest_obj);
        if (__builtin_expect(it == g_guest_to_obj.end() || !it->second.ptr, 0)) {
            return 1u;
        }
        IUnknown *u = it->second.ptr;
        uint32_t sidx = it->second.slot_idx;
        if (sidx != 0u && sidx < kObjSlotCap) {
            std::lock_guard<std::recursive_mutex> slk(g_slot_stripes[sidx & (kSlotStripes - 1u)]);
            rc = u->Release();
            if (__builtin_expect(rc == 0, 0)) {
                evict_guest_obj_locked(guest_obj, true, to_recycle);
            }
        } else {
            rc = u->Release();
            if (__builtin_expect(rc == 0, 0)) {
                evict_guest_obj_locked(guest_obj, true, to_recycle);
            }
        }
    }
    for (uint32_t va : to_recycle) {
        dw8_d3d9_recycle_guest_obj(va);
    }
    return static_cast<uint32_t>(rc);
}

uint32_t dw8_dxvk_get_resource_type(uint32_t guest_obj) {
    IDirect3DResource9 *res = lookup_as<IDirect3DResource9>(guest_obj);
    if (!res) return D3DRTYPE_SURFACE;
    return static_cast<uint32_t>(res->GetType());
}

uint32_t dw8_dxvk_res_get_device(uint32_t guest_obj, uint32_t *out_dev_va) {
    IDirect3DResource9 *res = lookup_as<IDirect3DResource9>(guest_obj);
    if (!res) {
        if (out_dev_va) *out_dev_va = g_active_device_va.load(std::memory_order_acquire);
        return hr_u32(D3D_OK);
    }
    IDirect3DDevice9 *dev = nullptr;
    HRESULT hr = res->GetDevice(&dev);
    if (SUCCEEDED(hr) && dev && out_dev_va) {
        *out_dev_va = wrap_real_obj(dev, DW8_D3D9_KIND_DEVICE);
    }
    return hr_u32(hr);
}

/* ============================================================================
 * Direct3DCreate9 & IDirect3D9
 * ============================================================================ */
int dw8_dxvk_direct3d_create9(uint32_t sdk_ver, uint32_t d3d_guest_va) {
#if !defined(_WIN32) && !defined(__ANDROID__)
    ensure_x11_wsi_for_dxvk();
    /* Mesa Dozen (dzn) exposes Vulkan 1.2 (< 1.3 required by DXVK 3.2.0), causing DXVK
     * to throw dxvk::DxvkError ("Device does not support Vulkan 1.3"). Route DXVK cleanly
     * to the system's conformant Vulkan 1.4 Lavapipe ICD when a dzn-only ICD is passed. */
    auto reroute_dzn_icd = [](const char *var_name) {
        const char *cur = std::getenv(var_name);
        if (cur && std::strstr(cur, "dzn") != nullptr && std::strstr(cur, "lvp") == nullptr) {
            const char *lvp = "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json";
            if (access(lvp, R_OK) != 0) lvp = "/usr/share/vulkan/icd.d/lvp_icd.json";
            if (access(lvp, R_OK) == 0) {
                std::fprintf(stderr,
                             "[d3d9/dxvk] Note: %s='%s' exposes Vulkan 1.2 (< 1.3 required by DXVK 3.2); "
                             "routing DXVK reference oracle to conformant Vulkan 1.4 Lavapipe (%s)\n",
                             var_name, cur, lvp);
                setenv(var_name, lvp, 1);
                setenv("LP_NUM_THREADS", "16", 0);
            }
        }
    };
    reroute_dzn_icd("VK_ICD_FILENAMES");
    reroute_dzn_icd("VK_DRIVER_FILES");
#endif
    /* dxvk-native requires DXVK_WSI_DRIVER to select SDL2 WSI on Linux. */
    setenv("DXVK_WSI_DRIVER", "SDL2", 0);

    IDirect3D9 *d3d = Direct3DCreate9(sdk_ver ? sdk_ver : D3D_SDK_VERSION);
    if (!d3d) {
        std::fprintf(stderr, "[d3d9/dxvk] Direct3DCreate9(sdk=0x%X) returned NULL!\n", sdk_ver);
        return 0;
    }
    bind_existing_guest(d3d_guest_va, d3d, DW8_D3D9_KIND_D3D9, 1280, 720, D3DFMT_X8R8G8B8);
    g_backend_active.store(true, std::memory_order_release);
    std::fprintf(stderr, "[d3d9/dxvk] Direct3DCreate9(sdk=0x%X) -> real dxvk IDirect3D9 %p (guest 0x%08X)\n",
                 sdk_ver, static_cast<void *>(d3d), d3d_guest_va);
    return 1;
}

uint32_t dw8_dxvk_d3d9_get_adapter_count(uint32_t d3d_va) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    return d3d ? d3d->GetAdapterCount() : 1u;
}

uint32_t dw8_dxvk_d3d9_get_adapter_identifier(uint32_t d3d_va, uint32_t adapter, uint32_t flags, uint32_t id_va) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d || !id_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DADAPTER_IDENTIFIER9 id{};
    HRESULT hr = d3d->GetAdapterIdentifier(adapter, flags, &id);
    if (SUCCEEDED(hr)) write_guest_adapter_id(id_va, id);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_d3d9_get_adapter_mode_count(uint32_t d3d_va, uint32_t adapter, uint32_t fmt) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d) return 0u;
    return static_cast<uint32_t>(build_adapter_modes(d3d, adapter, static_cast<D3DFORMAT>(fmt)).size());
}

uint32_t dw8_dxvk_d3d9_enum_adapter_modes(uint32_t d3d_va, uint32_t adapter, uint32_t fmt, uint32_t mode, uint32_t pmode_va) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d || !pmode_va) return hr_u32(D3DERR_INVALIDCALL);
    auto modes = build_adapter_modes(d3d, adapter, static_cast<D3DFORMAT>(fmt));
    if (mode >= modes.size()) return hr_u32(D3DERR_INVALIDCALL);
    std::memcpy(DW8_PTR(pmode_va), &modes[mode], sizeof(D3DDISPLAYMODE));
    return hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_d3d9_get_adapter_display_mode(uint32_t d3d_va, uint32_t adapter, uint32_t pmode_va) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d || !pmode_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DDISPLAYMODE dm{};
    HRESULT hr = d3d->GetAdapterDisplayMode(adapter, &dm);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(pmode_va), &dm, sizeof(dm));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_d3d9_check_device_type(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t disp_fmt, uint32_t bb_fmt, uint32_t windowed) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(d3d->CheckDeviceType(adapter, static_cast<D3DDEVTYPE>(dev_type),
                                       static_cast<D3DFORMAT>(disp_fmt), static_cast<D3DFORMAT>(bb_fmt),
                                       static_cast<BOOL>(windowed)));
}

uint32_t dw8_dxvk_d3d9_check_device_format(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t adapter_fmt, uint32_t usage, uint32_t rtype, uint32_t check_fmt) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(d3d->CheckDeviceFormat(adapter, static_cast<D3DDEVTYPE>(dev_type),
                                         static_cast<D3DFORMAT>(adapter_fmt), usage,
                                         static_cast<D3DRESOURCETYPE>(rtype), static_cast<D3DFORMAT>(check_fmt)));
}

uint32_t dw8_dxvk_d3d9_check_device_multisample_type(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t surf_fmt, uint32_t windowed, uint32_t ms_type, uint32_t pquality_va) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d) return hr_u32(D3DERR_INVALIDCALL);
    DWORD quality = 0;
    HRESULT hr = d3d->CheckDeviceMultiSampleType(adapter, static_cast<D3DDEVTYPE>(dev_type),
                                                 static_cast<D3DFORMAT>(surf_fmt), static_cast<BOOL>(windowed),
                                                 static_cast<D3DMULTISAMPLE_TYPE>(ms_type),
                                                 pquality_va ? &quality : nullptr);
    if (SUCCEEDED(hr) && pquality_va) wr32(pquality_va, quality);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_d3d9_check_depth_stencil_match(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t adapter_fmt, uint32_t rt_fmt, uint32_t ds_fmt) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(d3d->CheckDepthStencilMatch(adapter, static_cast<D3DDEVTYPE>(dev_type),
                                              static_cast<D3DFORMAT>(adapter_fmt), static_cast<D3DFORMAT>(rt_fmt),
                                              static_cast<D3DFORMAT>(ds_fmt)));
}

uint32_t dw8_dxvk_d3d9_check_device_format_conversion(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t src_fmt, uint32_t dst_fmt) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(d3d->CheckDeviceFormatConversion(adapter, static_cast<D3DDEVTYPE>(dev_type),
                                                   static_cast<D3DFORMAT>(src_fmt), static_cast<D3DFORMAT>(dst_fmt)));
}

uint32_t dw8_dxvk_d3d9_get_device_caps(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t caps_va) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d || !caps_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DCAPS9 caps{};
    HRESULT hr = d3d->GetDeviceCaps(adapter, static_cast<D3DDEVTYPE>(dev_type), &caps);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(caps_va), &caps, sizeof(caps));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_d3d9_create_device(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type,
                                     uint32_t guest_hwnd, uint32_t behavior_flags,
                                     uint32_t pp_va, uint32_t *out_dev_va) {
    IDirect3D9 *d3d = lookup_as<IDirect3D9>(d3d_va);
    if (!d3d || !pp_va || !out_dev_va) return hr_u32(D3DERR_INVALIDCALL);

#ifdef __ANDROID__
    if (dw8_android_wait_for_surface) {
        (void)dw8_android_wait_for_surface(3000u);
    }
    if (dw8_android_get_surface_generation) {
        g_android_surface_gen.store(dw8_android_get_surface_generation(), std::memory_order_release);
    }
#endif

    D3DPRESENT_PARAMETERS pp{};
    uint32_t guest_dev_hwnd = 0;
    read_guest_pp(pp_va, guest_hwnd, &pp, &guest_dev_hwnd);

    HWND focus_win = resolve_guest_hwnd(guest_hwnd, guest_dev_hwnd);
    if (!pp.hDeviceWindow) pp.hDeviceWindow = focus_win;

    /* Always enable D3DCREATE_MULTITHREADED: Launch.exe omits 0x04 even though it spawns
     * background Win32 asset streaming threads that concurrently create/lock/unlock resources. */
    const uint32_t mt_flags = behavior_flags | D3DCREATE_MULTITHREADED;
    IDirect3DDevice9 *dev = nullptr;
    HRESULT hr = d3d->CreateDevice(adapter, static_cast<D3DDEVTYPE>(dev_type),
                                   focus_win, mt_flags, &pp, &dev);
    if (FAILED(hr) && !pp.Windowed) {
        std::fprintf(stderr, "[d3d9/dxvk] Fullscreen CreateDevice failed (hr=0x%08X); retrying windowed...\n",
                     hr_u32(hr));
        pp.Windowed = TRUE;
        pp.FullScreen_RefreshRateInHz = 0;
        hr = d3d->CreateDevice(adapter, static_cast<D3DDEVTYPE>(dev_type),
                               focus_win, mt_flags, &pp, &dev);
    }

    if (FAILED(hr) || !dev) {
        std::fprintf(stderr, "[d3d9/dxvk] IDirect3D9::CreateDevice FAILED (hr=0x%08X, hwnd=%p, %ux%u)\n",
                     hr_u32(hr), static_cast<void *>(focus_win), pp.BackBufferWidth, pp.BackBufferHeight);
        *out_dev_va = 0;
        return hr_u32(hr);
    }

    DW8DxvkInteropDevice *ext_dev = nullptr;
    if (SUCCEEDED(dev->QueryInterface(kIID_ID3D9VkInteropDevice, reinterpret_cast<void **>(&ext_dev))) && ext_dev) {
        /* Non-owning pointer: &D3D9DeviceEx::m_d3d9Interop lives as long as dev stays alive. */
        ext_dev->Release();
    } else {
        ext_dev = nullptr;
    }

    write_guest_pp(pp_va, pp, guest_dev_hwnd);
    uint32_t dev_va = wrap_new_obj(dev, DW8_D3D9_KIND_DEVICE,
                                   pp.BackBufferWidth, pp.BackBufferHeight,
                                   static_cast<uint32_t>(pp.BackBufferFormat),
                                   0, guest_hwnd);
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        g_active_device.store(dev, std::memory_order_release);
        g_active_device_va.store(dev_va, std::memory_order_release);
        g_active_ext_dev.store(ext_dev, std::memory_order_release);
    }
    *out_dev_va = dev_va;
    std::fprintf(stderr, "[d3d9/dxvk] IDirect3D9::CreateDevice(guest_hwnd=0x%08X -> native=%p, %ux%u, fmt=%u, win=%d) -> real %p (guest 0x%08X)\n",
                 guest_hwnd, static_cast<void *>(focus_win), pp.BackBufferWidth, pp.BackBufferHeight,
                 static_cast<uint32_t>(pp.BackBufferFormat), pp.Windowed,
                 static_cast<void *>(dev), dev_va);
    return hr_u32(D3D_OK);
}

/* ============================================================================
 * IDirect3DDevice9 core
 * ============================================================================ */
uint32_t dw8_dxvk_dev_test_cooperative_level(uint32_t dev_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    return dev ? hr_u32(dev->TestCooperativeLevel()) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_dev_get_available_texture_mem(uint32_t dev_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    return dev ? dev->GetAvailableTextureMem() : (512u * 1024u * 1024u);
}

uint32_t dw8_dxvk_dev_evict_managed_resources(uint32_t dev_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    return dev ? hr_u32(dev->EvictManagedResources()) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_dev_get_direct3d(uint32_t dev_va, uint32_t *out_d3d_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_d3d_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3D9 *d3d = nullptr;
    HRESULT hr = dev->GetDirect3D(&d3d);
    if (SUCCEEDED(hr) && d3d) *out_d3d_va = wrap_real_obj(d3d, DW8_D3D9_KIND_D3D9);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_get_device_caps(uint32_t dev_va, uint32_t caps_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !caps_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DCAPS9 caps{};
    HRESULT hr = dev->GetDeviceCaps(&caps);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(caps_va), &caps, sizeof(caps));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_get_display_mode(uint32_t dev_va, uint32_t swapchain, uint32_t pmode_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !pmode_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DDISPLAYMODE dm{};
    HRESULT hr = dev->GetDisplayMode(swapchain, &dm);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(pmode_va), &dm, sizeof(dm));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_get_creation_parameters(uint32_t dev_va, uint32_t params_va) {
    ObjEntry e;
    if (!lookup_entry(dev_va, &e) || !e.ptr || !params_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DDevice9 *dev = static_cast<IDirect3DDevice9 *>(e.ptr);
    D3DDEVICE_CREATION_PARAMETERS cp{};
    HRESULT hr = dev->GetCreationParameters(&cp);
    if (SUCCEEDED(hr)) {
        wr32(params_va + 0x00, cp.AdapterOrdinal);
        wr32(params_va + 0x04, static_cast<uint32_t>(cp.DeviceType));
        wr32(params_va + 0x08, e.guest_focus_hwnd);
        wr32(params_va + 0x0C, cp.BehaviorFlags);
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_reset(uint32_t dev_va, uint32_t pp_va) {
    leave_render_frame_gate(false);
    ObjEntry e;
    if (!lookup_entry(dev_va, &e) || !e.ptr || !pp_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DDevice9 *dev = static_cast<IDirect3DDevice9 *>(e.ptr);
    D3DPRESENT_PARAMETERS pp{};
    uint32_t guest_dev_hwnd = 0;
    read_guest_pp(pp_va, e.guest_focus_hwnd, &pp, &guest_dev_hwnd);
    HRESULT hr = dev->Reset(&pp);
    if (FAILED(hr) && !pp.Windowed) {
        pp.Windowed = TRUE;
        pp.FullScreen_RefreshRateInHz = 0;
        hr = dev->Reset(&pp);
    }
    if (SUCCEEDED(hr)) write_guest_pp(pp_va, pp, guest_dev_hwnd);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_present(uint32_t dev_va, uint32_t src_rect_va, uint32_t dst_rect_va,
                              uint32_t override_hwnd, uint32_t dirty_va, uint32_t frame_num) {
    leave_render_frame_gate(false);
    note_render_thread(true);
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);

    /* Capture backbuffer BEFORE Present() so D3DSWAPEFFECT_DISCARD preserves the rendered frame */
    if (__builtin_expect(g_has_dump_frames.load(std::memory_order_acquire), 0)) {
        std::vector<std::string> dump_paths;
        {
            std::lock_guard<std::recursive_mutex> lk(g_mtx);
            for (const auto &entry : g_dump_frames) {
                if (entry.frame_num == frame_num && !entry.ppm_path.empty()) {
                    dump_paths.push_back(entry.ppm_path);
                }
            }
        }
        for (const auto &p : dump_paths) {
            dump_backbuffer_to_ppm(dev, frame_num, p);
        }
    }

    const RECT *src_rect = src_rect_va ? static_cast<const RECT *>(DW8_PTR(src_rect_va)) : nullptr;
    const RECT *dst_rect = dst_rect_va ? static_cast<const RECT *>(DW8_PTR(dst_rect_va)) : nullptr;
    HWND win = override_hwnd ? resolve_guest_hwnd(override_hwnd) : nullptr;
    const RGNDATA *dirty = dirty_va ? static_cast<const RGNDATA *>(DW8_PTR(dirty_va)) : nullptr;

#ifdef __ANDROID__
    if (dw8_android_begin_present && !dw8_android_begin_present()) {
        return hr_u32(D3D_OK);
    }
    g_in_present.fetch_add(1u, std::memory_order_acq_rel);
    HRESULT hr = dev->Present(src_rect, dst_rect, win, dirty);
    g_in_present.fetch_sub(1u, std::memory_order_acq_rel);
    if (dw8_android_end_present) {
        dw8_android_end_present();
    }
    return hr_u32(hr);
#else
    return hr_u32(dev->Present(src_rect, dst_rect, win, dirty));
#endif
}

uint32_t dw8_dxvk_dev_get_back_buffer(uint32_t dev_va, uint32_t swapchain, uint32_t backbuf,
                                      uint32_t type, uint32_t *out_surf_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = dev->GetBackBuffer(swapchain, backbuf, static_cast<D3DBACKBUFFER_TYPE>(type), &surf);
    if (SUCCEEDED(hr) && surf) {
        D3DSURFACE_DESC d{};
        surf->GetDesc(&d);
        *out_surf_va = wrap_real_obj(surf, DW8_D3D9_KIND_SURFACE, d.Width, d.Height, static_cast<uint32_t>(d.Format), 0, 0, d.Usage);
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

void dw8_dxvk_dev_set_gamma_ramp(uint32_t dev_va, uint32_t swapchain, uint32_t flags, uint32_t ramp_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !ramp_va) return;
    D3DGAMMARAMP ramp{};
    std::memcpy(&ramp, DW8_PTR(ramp_va), sizeof(ramp));
    dev->SetGammaRamp(swapchain, flags, &ramp);
}

void dw8_dxvk_dev_get_gamma_ramp(uint32_t dev_va, uint32_t swapchain, uint32_t ramp_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !ramp_va) return;
    D3DGAMMARAMP ramp{};
    dev->GetGammaRamp(swapchain, &ramp);
    std::memcpy(DW8_PTR(ramp_va), &ramp, sizeof(ramp));
}

/* ============================================================================
 * IDirect3DDevice9 resource creation
 * ============================================================================ */
uint32_t dw8_dxvk_dev_create_texture(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t levels,
                                     uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_tex_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DTexture9 *tex = nullptr;
    HRESULT hr = dev->CreateTexture(w, h, levels, usage, static_cast<D3DFORMAT>(fmt),
                                    static_cast<D3DPOOL>(pool), &tex, nullptr);
    if (SUCCEEDED(hr) && tex) {
        *out_tex_va = wrap_new_obj(tex, DW8_D3D9_KIND_TEXTURE, w, h, fmt, 0, 0, usage);
    } else {
        *out_tex_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_volume_texture(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t depth,
                                            uint32_t levels, uint32_t usage, uint32_t fmt,
                                            uint32_t pool, uint32_t *out_tex_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_tex_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVolumeTexture9 *tex = nullptr;
    HRESULT hr = dev->CreateVolumeTexture(w, h, depth, levels, usage, static_cast<D3DFORMAT>(fmt),
                                          static_cast<D3DPOOL>(pool), &tex, nullptr);
    if (SUCCEEDED(hr) && tex) {
        *out_tex_va = wrap_new_obj(tex, DW8_D3D9_KIND_VOLTEXTURE, w, h, fmt, 0, 0, usage, depth);
    } else {
        *out_tex_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_cube_texture(uint32_t dev_va, uint32_t edge, uint32_t levels,
                                          uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_tex_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DCubeTexture9 *tex = nullptr;
    HRESULT hr = dev->CreateCubeTexture(edge, levels, usage, static_cast<D3DFORMAT>(fmt),
                                        static_cast<D3DPOOL>(pool), &tex, nullptr);
    if (SUCCEEDED(hr) && tex) {
        *out_tex_va = wrap_new_obj(tex, DW8_D3D9_KIND_CUBETEXTURE, edge, edge, fmt, 0, 0, usage);
    } else {
        *out_tex_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_vertex_buffer(uint32_t dev_va, uint32_t length, uint32_t usage,
                                           uint32_t fvf, uint32_t pool, uint32_t *out_vb_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_vb_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVertexBuffer9 *vb = nullptr;
    HRESULT hr = dev->CreateVertexBuffer(length, usage, fvf, static_cast<D3DPOOL>(pool), &vb, nullptr);
    if (SUCCEEDED(hr) && vb) {
        *out_vb_va = wrap_new_obj(vb, DW8_D3D9_KIND_VBUFFER, length, 1, 0, length, 0, usage);
    } else {
        *out_vb_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_index_buffer(uint32_t dev_va, uint32_t length, uint32_t usage,
                                          uint32_t fmt, uint32_t pool, uint32_t *out_ib_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_ib_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DIndexBuffer9 *ib = nullptr;
    HRESULT hr = dev->CreateIndexBuffer(length, usage, static_cast<D3DFORMAT>(fmt),
                                        static_cast<D3DPOOL>(pool), &ib, nullptr);
    if (SUCCEEDED(hr) && ib) {
        *out_ib_va = wrap_new_obj(ib, DW8_D3D9_KIND_IBUFFER, length, 1, fmt, length, 0, usage);
    } else {
        *out_ib_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_render_target(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt,
                                           uint32_t ms_type, uint32_t ms_qual, uint32_t lockable,
                                           uint32_t *out_surf_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = dev->CreateRenderTarget(w, h, static_cast<D3DFORMAT>(fmt),
                                         static_cast<D3DMULTISAMPLE_TYPE>(ms_type), ms_qual,
                                         static_cast<BOOL>(lockable), &surf, nullptr);
    if (SUCCEEDED(hr) && surf) {
        *out_surf_va = wrap_new_obj(surf, DW8_D3D9_KIND_SURFACE, w, h, fmt);
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_depth_stencil_surface(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt,
                                                   uint32_t ms_type, uint32_t ms_qual, uint32_t discard,
                                                   uint32_t *out_surf_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = dev->CreateDepthStencilSurface(w, h, static_cast<D3DFORMAT>(fmt),
                                                static_cast<D3DMULTISAMPLE_TYPE>(ms_type), ms_qual,
                                                static_cast<BOOL>(discard), &surf, nullptr);
    if (SUCCEEDED(hr) && surf) {
        *out_surf_va = wrap_new_obj(surf, DW8_D3D9_KIND_SURFACE, w, h, fmt);
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_offscreen_plain_surface(uint32_t dev_va, uint32_t w, uint32_t h,
                                                     uint32_t fmt, uint32_t pool, uint32_t *out_surf_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = dev->CreateOffscreenPlainSurface(w, h, static_cast<D3DFORMAT>(fmt),
                                                  static_cast<D3DPOOL>(pool), &surf, nullptr);
    if (SUCCEEDED(hr) && surf) {
        *out_surf_va = wrap_new_obj(surf, DW8_D3D9_KIND_SURFACE, w, h, fmt);
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_vertex_declaration(uint32_t dev_va, uint32_t elems_va, uint32_t *out_decl_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !elems_va || !out_decl_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVertexDeclaration9 *decl = nullptr;
    const D3DVERTEXELEMENT9 *elems = static_cast<const D3DVERTEXELEMENT9 *>(DW8_PTR(elems_va));
    HRESULT hr = dev->CreateVertexDeclaration(elems, &decl);
    if (SUCCEEDED(hr) && decl) {
        *out_decl_va = wrap_new_obj(decl, DW8_D3D9_KIND_VDECL);
    } else {
        *out_decl_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_vertex_shader(uint32_t dev_va, uint32_t func_va, uint32_t *out_vs_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !func_va || !out_vs_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVertexShader9 *vs = nullptr;
    const DWORD *tokens = static_cast<const DWORD *>(DW8_PTR(func_va));
    HRESULT hr = dev->CreateVertexShader(tokens, &vs);
    if (SUCCEEDED(hr) && vs) {
        *out_vs_va = wrap_new_obj(vs, DW8_D3D9_KIND_VSHADER);
    } else {
        *out_vs_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_pixel_shader(uint32_t dev_va, uint32_t func_va, uint32_t *out_ps_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !func_va || !out_ps_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DPixelShader9 *ps = nullptr;
    const DWORD *tokens = static_cast<const DWORD *>(DW8_PTR(func_va));
    HRESULT hr = dev->CreatePixelShader(tokens, &ps);
    if (SUCCEEDED(hr) && ps) {
        *out_ps_va = wrap_new_obj(ps, DW8_D3D9_KIND_PSHADER);
    } else {
        *out_ps_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_state_block(uint32_t dev_va, uint32_t type, uint32_t *out_sb_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_sb_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DStateBlock9 *sb = nullptr;
    HRESULT hr = dev->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(type), &sb);
    if (SUCCEEDED(hr) && sb) {
        *out_sb_va = wrap_new_obj(sb, DW8_D3D9_KIND_STATEBLOCK);
    } else {
        *out_sb_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_create_query(uint32_t dev_va, uint32_t type, uint32_t *out_q_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DQuery9 *q = nullptr;
    HRESULT hr = dev->CreateQuery(static_cast<D3DQUERYTYPE>(type), out_q_va ? &q : nullptr);
    if (out_q_va) {
        *out_q_va = (SUCCEEDED(hr) && q) ? wrap_new_obj(q, DW8_D3D9_KIND_QUERY) : 0u;
    }
    return hr_u32(hr);
}

/* ============================================================================
 * IDirect3DDevice9 surface/texture ops & render targets
 * ============================================================================ */
uint32_t dw8_dxvk_dev_update_surface(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va,
                                     uint32_t dst_surf, uint32_t dst_pt_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *s = lookup_as<IDirect3DSurface9>(src_surf);
    IDirect3DSurface9 *d = lookup_as<IDirect3DSurface9>(dst_surf);
    const RECT *sr = src_rect_va ? static_cast<const RECT *>(DW8_PTR(src_rect_va)) : nullptr;
    const POINT *dp = dst_pt_va ? static_cast<const POINT *>(DW8_PTR(dst_pt_va)) : nullptr;
    return hr_u32(dev->UpdateSurface(s, sr, d, dp));
}

uint32_t dw8_dxvk_dev_update_texture(uint32_t dev_va, uint32_t src_tex, uint32_t dst_tex) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DBaseTexture9 *s = lookup_as<IDirect3DBaseTexture9>(src_tex);
    IDirect3DBaseTexture9 *d = lookup_as<IDirect3DBaseTexture9>(dst_tex);
    HRESULT hr = dev->UpdateTexture(s, d);
    if (SUCCEEDED(hr) && is_valid_guest_com_va(src_tex) && is_valid_guest_com_va(dst_tex)) {
        uint32_t spr = __atomic_load_n(reinterpret_cast<const uint32_t *>(DW8_PTR(src_tex + 0x1Cu)),
                                       __ATOMIC_RELAXED);
        __atomic_store_n(reinterpret_cast<uint32_t *>(DW8_PTR(dst_tex + 0x1Cu)),
                         spr, __ATOMIC_RELEASE);
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_get_render_target_data(uint32_t dev_va, uint32_t rt_surf, uint32_t dst_surf) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *rt = lookup_as<IDirect3DSurface9>(rt_surf);
    IDirect3DSurface9 *dst = lookup_as<IDirect3DSurface9>(dst_surf);
    return hr_u32(dev->GetRenderTargetData(rt, dst));
}

uint32_t dw8_dxvk_dev_stretch_rect(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va,
                                   uint32_t dst_surf, uint32_t dst_rect_va, uint32_t filter) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *s = lookup_as<IDirect3DSurface9>(src_surf);
    IDirect3DSurface9 *d = lookup_as<IDirect3DSurface9>(dst_surf);
    const RECT *sr = src_rect_va ? static_cast<const RECT *>(DW8_PTR(src_rect_va)) : nullptr;
    const RECT *dr = dst_rect_va ? static_cast<const RECT *>(DW8_PTR(dst_rect_va)) : nullptr;
    return hr_u32(dev->StretchRect(s, sr, d, dr, static_cast<D3DTEXTUREFILTERTYPE>(filter)));
}

uint32_t dw8_dxvk_dev_color_fill(uint32_t dev_va, uint32_t surf, uint32_t rect_va, uint32_t color) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *s = lookup_as<IDirect3DSurface9>(surf);
    const RECT *r = rect_va ? static_cast<const RECT *>(DW8_PTR(rect_va)) : nullptr;
    return hr_u32(dev->ColorFill(s, r, static_cast<D3DCOLOR>(color)));
}

uint32_t dw8_dxvk_dev_set_render_target(uint32_t dev_va, uint32_t rt_idx, uint32_t surf_va) {
    enter_render_frame_gate(false);
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *s = lookup_as<IDirect3DSurface9>(surf_va);
    return hr_u32(dev->SetRenderTarget(rt_idx, s));
}

uint32_t dw8_dxvk_dev_get_render_target(uint32_t dev_va, uint32_t rt_idx, uint32_t *out_surf_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = dev->GetRenderTarget(rt_idx, &surf);
    if (SUCCEEDED(hr) && surf) {
        D3DSURFACE_DESC d{};
        surf->GetDesc(&d);
        *out_surf_va = wrap_real_obj(surf, DW8_D3D9_KIND_SURFACE, d.Width, d.Height, static_cast<uint32_t>(d.Format));
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_depth_stencil_surface(uint32_t dev_va, uint32_t surf_va) {
    enter_render_frame_gate(false);
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *s = lookup_as<IDirect3DSurface9>(surf_va);
    return hr_u32(dev->SetDepthStencilSurface(s));
}

uint32_t dw8_dxvk_dev_get_depth_stencil_surface(uint32_t dev_va, uint32_t *out_surf_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = dev->GetDepthStencilSurface(&surf);
    if (SUCCEEDED(hr) && surf) {
        D3DSURFACE_DESC d{};
        surf->GetDesc(&d);
        *out_surf_va = wrap_real_obj(surf, DW8_D3D9_KIND_SURFACE, d.Width, d.Height, static_cast<uint32_t>(d.Format));
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

/* ============================================================================
 * IDirect3DDevice9 scene, clear, transforms, viewport, scissor
 * ============================================================================ */
uint32_t dw8_dxvk_dev_begin_scene(uint32_t dev_va) {
    enter_render_frame_gate(true);
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    const uint64_t tok = get_thread_token();
    if (g_render_thread_token.load(std::memory_order_acquire) == tok) {
        ++g_tls_nested_begin_scene;
    }
    return hr_u32(dev->BeginScene());
}

uint32_t dw8_dxvk_dev_end_scene(uint32_t dev_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    const HRESULT hr = dev ? dev->EndScene() : D3D_OK;
    const uint64_t tok = get_thread_token();
    if (g_render_thread_token.load(std::memory_order_acquire) == tok) {
        if (g_tls_nested_begin_scene > 0u) {
            --g_tls_nested_begin_scene;
        }
        if (g_tls_nested_begin_scene == 0u) {
            leave_render_frame_gate(true);
        }
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_clear(uint32_t dev_va, uint32_t count, uint32_t rects_va, uint32_t flags,
                            uint32_t color, float z, uint32_t stencil) {
    enter_render_frame_gate(false);
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    const D3DRECT *rects = (count && rects_va) ? static_cast<const D3DRECT *>(DW8_PTR(rects_va)) : nullptr;
    return hr_u32(dev->Clear(count, rects, flags, static_cast<D3DCOLOR>(color), z, stencil));
}

uint32_t dw8_dxvk_dev_set_transform(uint32_t dev_va, uint32_t state, uint32_t mat_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !mat_va) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(dev->SetTransform(static_cast<D3DTRANSFORMSTATETYPE>(state),
                                    static_cast<const D3DMATRIX *>(DW8_PTR(mat_va))));
}

uint32_t dw8_dxvk_dev_get_transform(uint32_t dev_va, uint32_t state, uint32_t mat_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !mat_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DMATRIX m{};
    HRESULT hr = dev->GetTransform(static_cast<D3DTRANSFORMSTATETYPE>(state), &m);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(mat_va), &m, sizeof(m));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_viewport(uint32_t dev_va, uint32_t vp_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !vp_va) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(dev->SetViewport(static_cast<const D3DVIEWPORT9 *>(DW8_PTR(vp_va))));
}

uint32_t dw8_dxvk_dev_get_viewport(uint32_t dev_va, uint32_t vp_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !vp_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DVIEWPORT9 vp{};
    HRESULT hr = dev->GetViewport(&vp);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(vp_va), &vp, sizeof(vp));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_scissor_rect(uint32_t dev_va, uint32_t rect_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !rect_va) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(dev->SetScissorRect(static_cast<const RECT *>(DW8_PTR(rect_va))));
}

uint32_t dw8_dxvk_dev_get_scissor_rect(uint32_t dev_va, uint32_t rect_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !rect_va) return hr_u32(D3DERR_INVALIDCALL);
    RECT r{};
    HRESULT hr = dev->GetScissorRect(&r);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(rect_va), &r, sizeof(r));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_clip_plane(uint32_t dev_va, uint32_t idx, uint32_t plane_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    if (!plane_va) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(dev->SetClipPlane(idx, static_cast<const float *>(DW8_PTR(plane_va))));
}

uint32_t dw8_dxvk_dev_get_clip_plane(uint32_t dev_va, uint32_t idx, uint32_t plane_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !plane_va) return hr_u32(D3DERR_INVALIDCALL);
    float plane[4] = {};
    HRESULT hr = dev->GetClipPlane(idx, plane);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(plane_va), plane, sizeof(plane));
    return hr_u32(hr);
}

/* ============================================================================
 * IDirect3DDevice9 states, textures, stateblocks
 * ============================================================================ */
uint32_t dw8_dxvk_dev_set_render_state(uint32_t dev_va, uint32_t state, uint32_t value) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    return hr_u32(dev->SetRenderState(static_cast<D3DRENDERSTATETYPE>(state), value));
}

uint32_t dw8_dxvk_dev_get_render_state(uint32_t dev_va, uint32_t state, uint32_t out_val_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_val_va) return hr_u32(D3DERR_INVALIDCALL);
    DWORD v = 0;
    HRESULT hr = dev->GetRenderState(static_cast<D3DRENDERSTATETYPE>(state), &v);
    if (SUCCEEDED(hr)) wr32(out_val_va, v);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_begin_state_block(uint32_t dev_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    return dev ? hr_u32(dev->BeginStateBlock()) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_dev_end_state_block(uint32_t dev_va, uint32_t *out_sb_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_sb_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DStateBlock9 *sb = nullptr;
    HRESULT hr = dev->EndStateBlock(&sb);
    if (SUCCEEDED(hr) && sb) {
        *out_sb_va = wrap_new_obj(sb, DW8_D3D9_KIND_STATEBLOCK);
    } else {
        *out_sb_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_get_texture(uint32_t dev_va, uint32_t stage, uint32_t *out_tex_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_tex_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DBaseTexture9 *tex = nullptr;
    HRESULT hr = dev->GetTexture(stage, &tex);
    if (SUCCEEDED(hr) && tex) {
        dw8_d3d9_obj_kind_t k = DW8_D3D9_KIND_TEXTURE;
        D3DRESOURCETYPE rt = tex->GetType();
        if (rt == D3DRTYPE_CUBETEXTURE) k = DW8_D3D9_KIND_CUBETEXTURE;
        else if (rt == D3DRTYPE_VOLUMETEXTURE) k = DW8_D3D9_KIND_VOLTEXTURE;
        *out_tex_va = wrap_real_obj(tex, k);
    } else {
        *out_tex_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_texture(uint32_t dev_va, uint32_t stage, uint32_t tex_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    IDirect3DBaseTexture9 *tex = lookup_as<IDirect3DBaseTexture9>(tex_va);
    return hr_u32(dev->SetTexture(stage, tex));
}

uint32_t dw8_dxvk_dev_get_texture_stage_state(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t out_val_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_val_va) return hr_u32(D3DERR_INVALIDCALL);
    DWORD v = 0;
    HRESULT hr = dev->GetTextureStageState(stage, static_cast<D3DTEXTURESTAGESTATETYPE>(type), &v);
    if (SUCCEEDED(hr)) wr32(out_val_va, v);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_texture_stage_state(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t value) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    return hr_u32(dev->SetTextureStageState(stage, static_cast<D3DTEXTURESTAGESTATETYPE>(type), value));
}

uint32_t dw8_dxvk_dev_get_sampler_state(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t out_val_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_val_va) return hr_u32(D3DERR_INVALIDCALL);
    DWORD v = 0;
    HRESULT hr = dev->GetSamplerState(sampler, static_cast<D3DSAMPLERSTATETYPE>(type), &v);
    if (SUCCEEDED(hr)) wr32(out_val_va, v);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_sampler_state(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t value) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    return hr_u32(dev->SetSamplerState(sampler, static_cast<D3DSAMPLERSTATETYPE>(type), value));
}

uint32_t dw8_dxvk_dev_validate_device(uint32_t dev_va, uint32_t out_passes_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    DWORD passes = 1;
    HRESULT hr = dev->ValidateDevice(&passes);
    if (out_passes_va) wr32(out_passes_va, passes);
    return hr_u32(hr);
}

/* ============================================================================
 * IDirect3DDevice9 shaders, constants, streams, drawing
 * ============================================================================ */
uint32_t dw8_dxvk_dev_set_vertex_declaration(uint32_t dev_va, uint32_t decl_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    IDirect3DVertexDeclaration9 *decl = lookup_as<IDirect3DVertexDeclaration9>(decl_va);
    return hr_u32(dev->SetVertexDeclaration(decl));
}

uint32_t dw8_dxvk_dev_get_vertex_declaration(uint32_t dev_va, uint32_t *out_decl_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_decl_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVertexDeclaration9 *decl = nullptr;
    HRESULT hr = dev->GetVertexDeclaration(&decl);
    *out_decl_va = (SUCCEEDED(hr) && decl) ? wrap_real_obj(decl, DW8_D3D9_KIND_VDECL) : 0u;
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_fvf(uint32_t dev_va, uint32_t fvf) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    return dev ? hr_u32(dev->SetFVF(fvf)) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_dev_get_fvf(uint32_t dev_va, uint32_t out_fvf_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_fvf_va) return hr_u32(D3DERR_INVALIDCALL);
    DWORD fvf = 0;
    HRESULT hr = dev->GetFVF(&fvf);
    if (SUCCEEDED(hr)) wr32(out_fvf_va, fvf);
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_vertex_shader(uint32_t dev_va, uint32_t vs_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    IDirect3DVertexShader9 *vs = lookup_as<IDirect3DVertexShader9>(vs_va);
    return hr_u32(dev->SetVertexShader(vs));
}

uint32_t dw8_dxvk_dev_get_vertex_shader(uint32_t dev_va, uint32_t *out_vs_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_vs_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVertexShader9 *vs = nullptr;
    HRESULT hr = dev->GetVertexShader(&vs);
    *out_vs_va = (SUCCEEDED(hr) && vs) ? wrap_real_obj(vs, DW8_D3D9_KIND_VSHADER) : 0u;
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_pixel_shader(uint32_t dev_va, uint32_t ps_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    IDirect3DPixelShader9 *ps = lookup_as<IDirect3DPixelShader9>(ps_va);
    return hr_u32(dev->SetPixelShader(ps));
}

uint32_t dw8_dxvk_dev_get_pixel_shader(uint32_t dev_va, uint32_t *out_ps_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_ps_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DPixelShader9 *ps = nullptr;
    HRESULT hr = dev->GetPixelShader(&ps);
    *out_ps_va = (SUCCEEDED(hr) && ps) ? wrap_real_obj(ps, DW8_D3D9_KIND_PSHADER) : 0u;
    return hr_u32(hr);
}

void dw8_dxvk_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    IDirect3DDevice9 *dev = g_active_device.load(std::memory_order_acquire);
    if (!dev || !data || vec4_count == 0) return;
    if (is_ps) dev->SetPixelShaderConstantF(start_reg, data, vec4_count);
    else       dev->SetVertexShaderConstantF(start_reg, data, vec4_count);
}

void dw8_dxvk_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count) {
    IDirect3DDevice9 *dev = g_active_device.load(std::memory_order_acquire);
    if (!dev || !data || vec4_count == 0) return;
    if (is_ps) dev->SetPixelShaderConstantI(start_reg, data, vec4_count);
    else       dev->SetVertexShaderConstantI(start_reg, data, vec4_count);
}

void dw8_dxvk_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count) {
    IDirect3DDevice9 *dev = g_active_device.load(std::memory_order_acquire);
    if (!dev || !data || count == 0) return;
    if (is_ps) dev->SetPixelShaderConstantB(start_reg, reinterpret_cast<const BOOL *>(data), count);
    else       dev->SetVertexShaderConstantB(start_reg, reinterpret_cast<const BOOL *>(data), count);
}

void dw8_dxvk_sync_shader_consts(float *vs_f, int32_t *vs_i, uint32_t *vs_b,
                                 float *ps_f, int32_t *ps_i, uint32_t *ps_b) {
    IDirect3DDevice9 *dev = g_active_device.load(std::memory_order_acquire);
    if (!dev) return;
    if (vs_f) (void)dev->GetVertexShaderConstantF(0, vs_f, 256);
    if (vs_i) (void)dev->GetVertexShaderConstantI(0, vs_i, 16);
    if (vs_b) {
        BOOL tmp_b[16]{};
        if (SUCCEEDED(dev->GetVertexShaderConstantB(0, tmp_b, 16))) {
            for (uint32_t i = 0; i < 16u; ++i) vs_b[i] = tmp_b[i] ? 1u : 0u;
        }
    }
    if (ps_f) (void)dev->GetPixelShaderConstantF(0, ps_f, 224);
    if (ps_i) (void)dev->GetPixelShaderConstantI(0, ps_i, 16);
    if (ps_b) {
        BOOL tmp_b[16]{};
        if (SUCCEEDED(dev->GetPixelShaderConstantB(0, tmp_b, 16))) {
            for (uint32_t i = 0; i < 16u; ++i) ps_b[i] = tmp_b[i] ? 1u : 0u;
        }
    }
}

uint32_t dw8_dxvk_dev_set_stream_source(uint32_t dev_va, uint32_t stream, uint32_t vb_va,
                                        uint32_t offset_bytes, uint32_t stride) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    IDirect3DVertexBuffer9 *vb = lookup_as<IDirect3DVertexBuffer9>(vb_va);
    return hr_u32(dev->SetStreamSource(stream, vb, offset_bytes, stride));
}

uint32_t dw8_dxvk_dev_get_stream_source(uint32_t dev_va, uint32_t stream, uint32_t *out_vb_va,
                                        uint32_t out_off_va, uint32_t out_stride_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVertexBuffer9 *vb = nullptr;
    UINT off = 0, stride = 0;
    HRESULT hr = dev->GetStreamSource(stream, &vb, &off, &stride);
    if (SUCCEEDED(hr)) {
        if (out_vb_va) *out_vb_va = vb ? wrap_real_obj(vb, DW8_D3D9_KIND_VBUFFER) : 0u;
        if (out_off_va) wr32(out_off_va, off);
        if (out_stride_va) wr32(out_stride_va, stride);
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_set_stream_source_freq(uint32_t dev_va, uint32_t stream, uint32_t setting) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    return dev ? hr_u32(dev->SetStreamSourceFreq(stream, setting)) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_dev_set_indices(uint32_t dev_va, uint32_t ib_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    IDirect3DIndexBuffer9 *ib = lookup_as<IDirect3DIndexBuffer9>(ib_va);
    return hr_u32(dev->SetIndices(ib));
}

uint32_t dw8_dxvk_dev_get_indices(uint32_t dev_va, uint32_t *out_ib_va) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !out_ib_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DIndexBuffer9 *ib = nullptr;
    HRESULT hr = dev->GetIndices(&ib);
    *out_ib_va = (SUCCEEDED(hr) && ib) ? wrap_real_obj(ib, DW8_D3D9_KIND_IBUFFER) : 0u;
    return hr_u32(hr);
}

uint32_t dw8_dxvk_dev_draw_primitive(uint32_t dev_va, uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    return hr_u32(dev->DrawPrimitive(static_cast<D3DPRIMITIVETYPE>(prim_type), start_vertex, prim_count));
}

uint32_t dw8_dxvk_dev_draw_indexed_primitive(uint32_t dev_va, uint32_t prim_type, int32_t base_vtx,
                                             uint32_t min_idx, uint32_t num_verts,
                                             uint32_t start_idx, uint32_t prim_count) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev) return hr_u32(D3D_OK);
    return hr_u32(dev->DrawIndexedPrimitive(static_cast<D3DPRIMITIVETYPE>(prim_type),
                                            base_vtx, min_idx, num_verts, start_idx, prim_count));
}

uint32_t dw8_dxvk_dev_draw_primitive_up(uint32_t dev_va, uint32_t prim_type, uint32_t prim_count,
                                        uint32_t data_va, uint32_t stride) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !data_va) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(dev->DrawPrimitiveUP(static_cast<D3DPRIMITIVETYPE>(prim_type),
                                       prim_count, DW8_PTR(data_va), stride));
}

uint32_t dw8_dxvk_dev_draw_indexed_primitive_up(uint32_t dev_va, uint32_t prim_type,
                                                uint32_t min_vtx, uint32_t num_verts, uint32_t prim_count,
                                                uint32_t idx_va, uint32_t idx_fmt,
                                                uint32_t vtx_va, uint32_t stride) {
    IDirect3DDevice9 *dev = lookup_as<IDirect3DDevice9>(dev_va);
    if (!dev || !idx_va || !vtx_va) return hr_u32(D3DERR_INVALIDCALL);
    return hr_u32(dev->DrawIndexedPrimitiveUP(static_cast<D3DPRIMITIVETYPE>(prim_type),
                                              min_vtx, num_verts, prim_count,
                                              DW8_PTR(idx_va), static_cast<D3DFORMAT>(idx_fmt),
                                              DW8_PTR(vtx_va), stride));
}

/* ============================================================================
 * IDirect3DSurface9
 * ============================================================================ */
uint32_t dw8_dxvk_surf_get_desc(uint32_t surf_va, uint32_t desc_va) {
    IDirect3DSurface9 *surf = lookup_as<IDirect3DSurface9>(surf_va);
    if (!surf || !desc_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DSURFACE_DESC d{};
    HRESULT hr = surf->GetDesc(&d);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(desc_va), &d, sizeof(d));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_surf_lock_rect(uint32_t surf_va, uint32_t lr_va, uint32_t rect_va, uint32_t flags) {
    DxvkDeviceLockGuard dev_lock;
    ObjEntry e;
    if (!lookup_entry(surf_va, &e) || !e.ptr || !lr_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = static_cast<IDirect3DSurface9 *>(e.ptr);
    D3DSURFACE_DESC desc{};
    if (e.width != 0 && e.height != 0 && e.format != 0) {
        desc.Width  = e.width;
        desc.Height = e.height;
        desc.Format = static_cast<D3DFORMAT>(e.format);
    } else {
        surf->GetDesc(&desc);
    }
    const RECT *rect = rect_va ? static_cast<const RECT *>(DW8_PTR(rect_va)) : nullptr;
    D3DLOCKED_RECT real_lr{};
    HRESULT hr = surf->LockRect(&real_lr, rect, flags);
    if (FAILED(hr)) return hr_u32(hr);
    uint32_t br = bridge_lock_2d(surf_va, 0, desc, real_lr, rect, flags, lr_va);
    if (br != hr_u32(D3D_OK)) surf->UnlockRect();
    return br;
}

uint32_t dw8_dxvk_surf_unlock_rect(uint32_t surf_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DSurface9 *surf = lookup_as<IDirect3DSurface9>(surf_va);
    if (!surf) return hr_u32(D3D_OK);
    bridge_unlock_2d_commit(surf_va, 0);
    return hr_u32(surf->UnlockRect());
}

/* ============================================================================
 * IDirect3DTexture9
 * ============================================================================ */
uint32_t dw8_dxvk_tex_get_level_count(uint32_t tex_va) {
    IDirect3DBaseTexture9 *tex = lookup_as<IDirect3DBaseTexture9>(tex_va);
    return tex ? tex->GetLevelCount() : 1u;
}

uint32_t dw8_dxvk_tex_set_lod(uint32_t tex_va, uint32_t lod) {
    IDirect3DBaseTexture9 *tex = lookup_as<IDirect3DBaseTexture9>(tex_va);
    return tex ? tex->SetLOD(lod) : 0u;
}

uint32_t dw8_dxvk_tex_get_lod(uint32_t tex_va) {
    IDirect3DBaseTexture9 *tex = lookup_as<IDirect3DBaseTexture9>(tex_va);
    return tex ? tex->GetLOD() : 0u;
}

void dw8_dxvk_tex_generate_mip_sublevels(uint32_t tex_va) {
    IDirect3DBaseTexture9 *tex = lookup_as<IDirect3DBaseTexture9>(tex_va);
    if (tex) tex->GenerateMipSubLevels();
}

uint32_t dw8_dxvk_tex_get_level_desc(uint32_t tex_va, uint32_t level, uint32_t desc_va) {
    IDirect3DTexture9 *tex = lookup_as<IDirect3DTexture9>(tex_va);
    if (!tex || !desc_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DSURFACE_DESC d{};
    HRESULT hr = tex->GetLevelDesc(level, &d);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(desc_va), &d, sizeof(d));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_tex_get_surface_level(uint32_t tex_va, uint32_t level, uint32_t *out_surf_va) {
    IDirect3DTexture9 *tex = lookup_as<IDirect3DTexture9>(tex_va);
    if (!tex || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = tex->GetSurfaceLevel(level, &surf);
    if (SUCCEEDED(hr) && surf) {
        D3DSURFACE_DESC d{};
        surf->GetDesc(&d);
        *out_surf_va = wrap_real_obj(surf, DW8_D3D9_KIND_SURFACE, d.Width, d.Height,
                                     static_cast<uint32_t>(d.Format), 0, 0, d.Usage,
                                     false, tex_va);
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_tex_lock_rect(uint32_t tex_va, uint32_t level, uint32_t lr_va, uint32_t rect_va, uint32_t flags) {
    DxvkDeviceLockGuard dev_lock;
    ObjEntry e;
    if (!lookup_entry(tex_va, &e) || !e.ptr || !lr_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DTexture9 *tex = static_cast<IDirect3DTexture9 *>(e.ptr);
    D3DSURFACE_DESC desc{};
    if (level == 0 && e.width != 0 && e.height != 0 && e.format != 0) {
        desc.Width  = e.width;
        desc.Height = e.height;
        desc.Format = static_cast<D3DFORMAT>(e.format);
    } else {
        tex->GetLevelDesc(level, &desc);
    }
    const RECT *rect = rect_va ? static_cast<const RECT *>(DW8_PTR(rect_va)) : nullptr;
    D3DLOCKED_RECT real_lr{};
    HRESULT hr = tex->LockRect(level, &real_lr, rect, flags);
    if (FAILED(hr)) return hr_u32(hr);
    uint16_t subres = static_cast<uint16_t>(level & 0xFFu);
    uint32_t br = bridge_lock_2d(tex_va, subres, desc, real_lr, rect, flags, lr_va);
    if (br != hr_u32(D3D_OK)) tex->UnlockRect(level);
    return br;
}

uint32_t dw8_dxvk_tex_unlock_rect(uint32_t tex_va, uint32_t level) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DTexture9 *tex = lookup_as<IDirect3DTexture9>(tex_va);
    if (!tex) return hr_u32(D3D_OK);
    bridge_unlock_2d_commit(tex_va, static_cast<uint16_t>(level & 0xFFu));
    return hr_u32(tex->UnlockRect(level));
}

uint32_t dw8_dxvk_tex_add_dirty_rect(uint32_t tex_va, uint32_t rect_va) {
    IDirect3DTexture9 *tex = lookup_as<IDirect3DTexture9>(tex_va);
    if (!tex) return hr_u32(D3D_OK);
    const RECT *r = rect_va ? static_cast<const RECT *>(DW8_PTR(rect_va)) : nullptr;
    return hr_u32(tex->AddDirtyRect(r));
}

static uint32_t tex_upload_bgra_impl(uint32_t tex_va, const uint8_t *bgra_top_down,
                                     uint32_t width, uint32_t height, uint32_t src_stride,
                                     bool bottom_up) {
    if (!dw8_dxvk_is_active() || !bgra_top_down || !width || !height) {
        return hr_u32(D3DERR_INVALIDCALL);
    }
    IDirect3DTexture9 *tex = lookup_as<IDirect3DTexture9>(tex_va);
    if (!tex) {
        return hr_u32(D3DERR_INVALIDCALL);
    }

    D3DSURFACE_DESC desc{};
    HRESULT hr = tex->GetLevelDesc(0, &desc);
    if (FAILED(hr)) {
        return hr_u32(hr);
    }

    const uint32_t copy_w = std::min(width, static_cast<uint32_t>(desc.Width));
    const uint32_t copy_h = std::min(height, static_cast<uint32_t>(desc.Height));
    if (!copy_w || !copy_h) {
        return hr_u32(D3DERR_INVALIDCALL);
    }

    RECT sub_rect = { 0, 0, static_cast<LONG>(copy_w), static_cast<LONG>(copy_h) };
    D3DLOCKED_RECT real_lr{};
    hr = tex->LockRect(0, &real_lr, &sub_rect, 0);
    if (FAILED(hr)) {
        hr = tex->LockRect(0, &real_lr, nullptr, 0);
        if (FAILED(hr)) {
            return hr_u32(hr);
        }
    }

    if (!real_lr.pBits || real_lr.Pitch <= 0) {
        tex->UnlockRect(0);
        return hr_u32(D3DERR_INVALIDCALL);
    }

    uint8_t *dst_base = static_cast<uint8_t *>(real_lr.pBits);
    const size_t dst_pitch = static_cast<size_t>(real_lr.Pitch);
    const size_t row_bytes = static_cast<size_t>(copy_w) * 4u;
    for (uint32_t y = 0; y < copy_h; ++y) {
        const uint8_t *src_row = bgra_top_down + static_cast<size_t>(y) * src_stride;
        const uint32_t dst_y = bottom_up ? (copy_h - 1u - y) : y;
        uint8_t *dst_row = dst_base + static_cast<size_t>(dst_y) * dst_pitch;
        std::memcpy(dst_row, src_row, row_bytes);
    }

    tex->UnlockRect(0);
    return hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_tex_upload_bgra_bottom_up(uint32_t tex_va, const uint8_t *bgra_top_down,
                                            uint32_t width, uint32_t height, uint32_t src_stride) {
    return tex_upload_bgra_impl(tex_va, bgra_top_down, width, height, src_stride, true);
}

uint32_t dw8_dxvk_tex_upload_bgra_top_down(uint32_t tex_va, const uint8_t *bgra_top_down,
                                           uint32_t width, uint32_t height, uint32_t src_stride) {
    return tex_upload_bgra_impl(tex_va, bgra_top_down, width, height, src_stride, false);
}

/* ============================================================================
 * IDirect3DCubeTexture9
 * ============================================================================ */
uint32_t dw8_dxvk_cube_get_level_desc(uint32_t cube_va, uint32_t level, uint32_t desc_va) {
    IDirect3DCubeTexture9 *cube = lookup_as<IDirect3DCubeTexture9>(cube_va);
    if (!cube || !desc_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DSURFACE_DESC d{};
    HRESULT hr = cube->GetLevelDesc(level, &d);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(desc_va), &d, sizeof(d));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_cube_get_cubemap_surface(uint32_t cube_va, uint32_t face, uint32_t level, uint32_t *out_surf_va) {
    IDirect3DCubeTexture9 *cube = lookup_as<IDirect3DCubeTexture9>(cube_va);
    if (!cube || !out_surf_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DSurface9 *surf = nullptr;
    HRESULT hr = cube->GetCubeMapSurface(static_cast<D3DCUBEMAP_FACES>(face), level, &surf);
    if (SUCCEEDED(hr) && surf) {
        D3DSURFACE_DESC d{};
        surf->GetDesc(&d);
        *out_surf_va = wrap_real_obj(surf, DW8_D3D9_KIND_SURFACE, d.Width, d.Height,
                                     static_cast<uint32_t>(d.Format), 0, 0, d.Usage,
                                     false, cube_va);
    } else {
        *out_surf_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_cube_lock_rect(uint32_t cube_va, uint32_t face, uint32_t level,
                                 uint32_t lr_va, uint32_t rect_va, uint32_t flags) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DCubeTexture9 *cube = lookup_as<IDirect3DCubeTexture9>(cube_va);
    if (!cube || !lr_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DSURFACE_DESC desc{};
    cube->GetLevelDesc(level, &desc);
    const RECT *rect = rect_va ? static_cast<const RECT *>(DW8_PTR(rect_va)) : nullptr;
    D3DLOCKED_RECT real_lr{};
    HRESULT hr = cube->LockRect(static_cast<D3DCUBEMAP_FACES>(face), level, &real_lr, rect, flags);
    if (FAILED(hr)) return hr_u32(hr);
    uint16_t subres = static_cast<uint16_t>(((face & 0xFu) << 8) | (level & 0xFFu));
    uint32_t br = bridge_lock_2d(cube_va, subres, desc, real_lr, rect, flags, lr_va);
    if (br != hr_u32(D3D_OK)) cube->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level);
    return br;
}

uint32_t dw8_dxvk_cube_unlock_rect(uint32_t cube_va, uint32_t face, uint32_t level) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DCubeTexture9 *cube = lookup_as<IDirect3DCubeTexture9>(cube_va);
    if (!cube) return hr_u32(D3D_OK);
    uint16_t subres = static_cast<uint16_t>(((face & 0xFu) << 8) | (level & 0xFFu));
    bridge_unlock_2d_commit(cube_va, subres);
    return hr_u32(cube->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level));
}

uint32_t dw8_dxvk_cube_add_dirty_rect(uint32_t cube_va, uint32_t face, uint32_t rect_va) {
    IDirect3DCubeTexture9 *cube = lookup_as<IDirect3DCubeTexture9>(cube_va);
    if (!cube) return hr_u32(D3D_OK);
    const RECT *r = rect_va ? static_cast<const RECT *>(DW8_PTR(rect_va)) : nullptr;
    return hr_u32(cube->AddDirtyRect(static_cast<D3DCUBEMAP_FACES>(face), r));
}

/* ============================================================================
 * IDirect3DVolumeTexture9 & IDirect3DVolume9
 * ============================================================================ */
uint32_t dw8_dxvk_voltex_get_level_desc(uint32_t voltex_va, uint32_t level, uint32_t desc_va) {
    IDirect3DVolumeTexture9 *voltex = lookup_as<IDirect3DVolumeTexture9>(voltex_va);
    if (!voltex || !desc_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DVOLUME_DESC d{};
    HRESULT hr = voltex->GetLevelDesc(level, &d);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(desc_va), &d, sizeof(d));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_voltex_get_volume_level(uint32_t voltex_va, uint32_t level, uint32_t *out_vol_va) {
    IDirect3DVolumeTexture9 *voltex = lookup_as<IDirect3DVolumeTexture9>(voltex_va);
    if (!voltex || !out_vol_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVolume9 *vol = nullptr;
    HRESULT hr = voltex->GetVolumeLevel(level, &vol);
    if (SUCCEEDED(hr) && vol) {
        D3DVOLUME_DESC d{};
        vol->GetDesc(&d);
        *out_vol_va = wrap_real_obj(vol, DW8_D3D9_KIND_VOLUME, d.Width, d.Height,
                                    static_cast<uint32_t>(d.Format), 0, 0, d.Usage,
                                    false, voltex_va, d.Depth);
    } else {
        *out_vol_va = 0;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_voltex_lock_box(uint32_t voltex_va, uint32_t level, uint32_t lb_va, uint32_t box_va, uint32_t flags) {
    DxvkDeviceLockGuard dev_lock;
    ObjEntry e;
    if (!lookup_entry(voltex_va, &e) || !e.ptr || !lb_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVolumeTexture9 *voltex = static_cast<IDirect3DVolumeTexture9 *>(e.ptr);
    D3DVOLUME_DESC desc{};
    if (level == 0 && e.width != 0 && e.height != 0 && e.depth != 0 && e.format != 0) {
        desc.Width  = e.width;
        desc.Height = e.height;
        desc.Depth  = e.depth;
        desc.Format = static_cast<D3DFORMAT>(e.format);
    } else {
        voltex->GetLevelDesc(level, &desc);
    }
    const D3DBOX *box = box_va ? static_cast<const D3DBOX *>(DW8_PTR(box_va)) : nullptr;
    D3DLOCKED_BOX real_lb{};
    HRESULT hr = voltex->LockBox(level, &real_lb, box, flags);
    if (FAILED(hr)) return hr_u32(hr);
    uint16_t subres = static_cast<uint16_t>(level & 0xFFu);
    uint32_t br = bridge_lock_3d(voltex_va, subres, desc, real_lb, box, flags, lb_va);
    if (br != hr_u32(D3D_OK)) voltex->UnlockBox(level);
    return br;
}

uint32_t dw8_dxvk_voltex_unlock_box(uint32_t voltex_va, uint32_t level) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DVolumeTexture9 *voltex = lookup_as<IDirect3DVolumeTexture9>(voltex_va);
    if (!voltex) return hr_u32(D3D_OK);
    bridge_unlock_3d_commit(voltex_va, static_cast<uint16_t>(level & 0xFFu));
    return hr_u32(voltex->UnlockBox(level));
}

uint32_t dw8_dxvk_voltex_add_dirty_box(uint32_t voltex_va, uint32_t box_va) {
    IDirect3DVolumeTexture9 *voltex = lookup_as<IDirect3DVolumeTexture9>(voltex_va);
    if (!voltex) return hr_u32(D3D_OK);
    const D3DBOX *b = box_va ? static_cast<const D3DBOX *>(DW8_PTR(box_va)) : nullptr;
    return hr_u32(voltex->AddDirtyBox(b));
}

uint32_t dw8_dxvk_vol_get_device(uint32_t vol_va, uint32_t *out_dev_va) {
    IDirect3DVolume9 *vol = lookup_as<IDirect3DVolume9>(vol_va);
    if (!vol || !out_dev_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DDevice9 *dev = nullptr;
    HRESULT hr = vol->GetDevice(&dev);
    *out_dev_va = (SUCCEEDED(hr) && dev) ? wrap_real_obj(dev, DW8_D3D9_KIND_DEVICE) : 0u;
    return hr_u32(hr);
}

uint32_t dw8_dxvk_vol_get_container(uint32_t vol_va, uint32_t iid_va, uint32_t *out_va) {
    IDirect3DVolume9 *vol = lookup_as<IDirect3DVolume9>(vol_va);
    if (!vol || !iid_va || !out_va) return hr_u32(D3DERR_INVALIDCALL);
    IID iid{};
    std::memcpy(&iid, DW8_PTR(iid_va), sizeof(iid));
    void *container = nullptr;
    HRESULT hr = vol->GetContainer(iid, &container);
    if (SUCCEEDED(hr) && container) {
        *out_va = wrap_real_obj(static_cast<IUnknown *>(container), DW8_D3D9_KIND_VOLTEXTURE);
    } else {
        *out_va = 0u;
    }
    return hr_u32(hr);
}

uint32_t dw8_dxvk_vol_get_desc(uint32_t vol_va, uint32_t desc_va) {
    IDirect3DVolume9 *vol = lookup_as<IDirect3DVolume9>(vol_va);
    if (!vol || !desc_va) return hr_u32(D3DERR_INVALIDCALL);
    D3DVOLUME_DESC d{};
    HRESULT hr = vol->GetDesc(&d);
    if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(desc_va), &d, sizeof(d));
    return hr_u32(hr);
}

uint32_t dw8_dxvk_vol_lock_box(uint32_t vol_va, uint32_t lb_va, uint32_t box_va, uint32_t flags) {
    DxvkDeviceLockGuard dev_lock;
    ObjEntry e;
    if (!lookup_entry(vol_va, &e) || !e.ptr || !lb_va) return hr_u32(D3DERR_INVALIDCALL);
    IDirect3DVolume9 *vol = static_cast<IDirect3DVolume9 *>(e.ptr);
    D3DVOLUME_DESC desc{};
    if (e.width != 0 && e.height != 0 && e.depth != 0 && e.format != 0) {
        desc.Width  = e.width;
        desc.Height = e.height;
        desc.Depth  = e.depth;
        desc.Format = static_cast<D3DFORMAT>(e.format);
    } else {
        vol->GetDesc(&desc);
    }
    const D3DBOX *box = box_va ? static_cast<const D3DBOX *>(DW8_PTR(box_va)) : nullptr;
    D3DLOCKED_BOX real_lb{};
    HRESULT hr = vol->LockBox(&real_lb, box, flags);
    if (FAILED(hr)) return hr_u32(hr);
    uint32_t br = bridge_lock_3d(vol_va, 0, desc, real_lb, box, flags, lb_va);
    if (br != hr_u32(D3D_OK)) vol->UnlockBox();
    return br;
}

uint32_t dw8_dxvk_vol_unlock_box(uint32_t vol_va) {
    DxvkDeviceLockGuard dev_lock;
    IDirect3DVolume9 *vol = lookup_as<IDirect3DVolume9>(vol_va);
    if (!vol) return hr_u32(D3D_OK);
    bridge_unlock_3d_commit(vol_va, 0);
    return hr_u32(vol->UnlockBox());
}

/* ============================================================================
 * IDirect3DVertexBuffer9 & IDirect3DIndexBuffer9 (32<->64 shadow buffer bridge)
 * ============================================================================ */
uint32_t dw8_dxvk_buf_lock(uint32_t buf_va, uint32_t offset, uint32_t size,
                           uint32_t ppdata_va, uint32_t flags) {
    if (!ppdata_va) return hr_u32(D3DERR_INVALIDCALL);
    DxvkDeviceLockGuard dev_lock;

    /* Striped-locked fast path via inline ObjSlot shadow state */
    if (ObjSlot *s = lookup_slot(buf_va)) {
        uint32_t slot_idx = static_cast<uint32_t>(s - g_obj_slots);
        std::lock_guard<std::recursive_mutex> slk(g_slot_stripes[slot_idx & (kSlotStripes - 1u)]);
        uint32_t cur_gtag = __atomic_load_n(
            reinterpret_cast<const uint32_t *>(DW8_PTR(buf_va + 0x18u)),
            __ATOMIC_ACQUIRE);
        if (__builtin_expect(cur_gtag != 0u &&
                             s->tag.load(std::memory_order_acquire) == cur_gtag &&
                             s->va.load(std::memory_order_relaxed) == buf_va, 1)) {
            IUnknown *u = s->ptr.load(std::memory_order_relaxed);
            if (!u) return hr_u32(D3DERR_INVALIDCALL);

            void *real_ptr = nullptr;
            HRESULT hr = D3DERR_INVALIDCALL;
            uint32_t total_len = s->length_bytes;
            uint32_t usage     = s->usage;

            if (s->kind == DW8_D3D9_KIND_VBUFFER) {
                IDirect3DVertexBuffer9 *vb = static_cast<IDirect3DVertexBuffer9 *>(u);
                if (__builtin_expect(total_len == 0u, 0)) {
                    D3DVERTEXBUFFER_DESC d{};
                    if (SUCCEEDED(vb->GetDesc(&d))) {
                        total_len = d.Size;
                        usage     = d.Usage;
                        s->length_bytes = total_len;
                        s->usage        = usage;
                    }
                }
                hr = vb->Lock(offset, size, &real_ptr, flags);
            } else if (s->kind == DW8_D3D9_KIND_IBUFFER) {
                IDirect3DIndexBuffer9 *ib = static_cast<IDirect3DIndexBuffer9 *>(u);
                if (__builtin_expect(total_len == 0u, 0)) {
                    D3DINDEXBUFFER_DESC d{};
                    if (SUCCEEDED(ib->GetDesc(&d))) {
                        total_len = d.Size;
                        usage     = d.Usage;
                        s->length_bytes = total_len;
                        s->usage        = usage;
                    }
                }
                hr = ib->Lock(offset, size, &real_ptr, flags);
            } else {
                return hr_u32(D3DERR_INVALIDCALL);
            }

            if (FAILED(hr)) return hr_u32(hr);

            uint32_t lock_bytes = size;
            if (lock_bytes == 0u) {
                lock_bytes = (offset < total_len) ? (total_len - offset) : total_len;
            }
            if (lock_bytes == 0u) lock_bytes = 64u;

            uint64_t end64 = static_cast<uint64_t>(offset) + static_cast<uint64_t>(lock_bytes);
            if (__builtin_expect(end64 > 256ULL * 1024ULL * 1024ULL, 0)) {
                if (s->kind == DW8_D3D9_KIND_VBUFFER) static_cast<IDirect3DVertexBuffer9 *>(u)->Unlock();
                else static_cast<IDirect3DIndexBuffer9 *>(u)->Unlock();
                return hr_u32(D3DERR_INVALIDCALL);
            }
            uint32_t needed_cap = std::max(total_len, static_cast<uint32_t>(end64));
            if (needed_cap == 0u) needed_cap = 64u;

            const bool need_readback =
                (real_ptr != nullptr &&
                 s->buf_ever_unlocked != 0u &&
                 !(flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) &&
                 !(usage & D3DUSAGE_WRITEONLY));

            if (__builtin_expect(s->buf_locked != 0u, 0)) {
                uint32_t extra_sva = dw8_heap_alloc(lock_bytes, 1);
                if (!extra_sva) {
                    if (s->kind == DW8_D3D9_KIND_VBUFFER) static_cast<IDirect3DVertexBuffer9 *>(u)->Unlock();
                    else static_cast<IDirect3DIndexBuffer9 *>(u)->Unlock();
                    return hr_u32(E_OUTOFMEMORY);
                }
                if (need_readback) {
                    std::memcpy(DW8_PTR(extra_sva), real_ptr, lock_bytes);
                }
                {
                    std::lock_guard<std::mutex> elk(g_extra_locks_mtx);
                    g_extra_buf_locks[buf_va].push_back(ExtraBufLock{
                        real_ptr, extra_sva, extra_sva, lock_bytes, flags
                    });
                    g_extra_buf_lock_count.fetch_add(1u, std::memory_order_relaxed);
                }
                wr32(ppdata_va, extra_sva);
                return hr_u32(D3D_OK);
            }

            if (__builtin_expect(s->buf_shadow_va == 0u || s->buf_shadow_cap < needed_cap, 0)) {
                uint32_t new_va = dw8_heap_alloc(needed_cap, 1);
                if (!new_va) {
                    if (s->kind == DW8_D3D9_KIND_VBUFFER) static_cast<IDirect3DVertexBuffer9 *>(u)->Unlock();
                    else static_cast<IDirect3DIndexBuffer9 *>(u)->Unlock();
                    return hr_u32(E_OUTOFMEMORY);
                }
                if (s->buf_shadow_va != 0u) {
                    if (s->buf_ever_unlocked) {
                        std::memcpy(DW8_PTR(new_va), DW8_PTR(s->buf_shadow_va), s->buf_shadow_cap);
                    }
                    dw8_heap_free(s->buf_shadow_va);
                }
                s->buf_shadow_va  = new_va;
                s->buf_shadow_cap = needed_cap;
            }

            uint32_t lock_va = s->buf_shadow_va + offset;
            s->buf_real_ptr    = real_ptr;
            s->buf_lock_va     = lock_va;
            s->buf_linear_size = lock_bytes;
            s->buf_locked      = (flags & D3DLOCK_READONLY) ? 2u : 1u;

            /* Skip uncached/WC mapped VRAM readback on DISCARD, NOOVERWRITE, WRITEONLY, or unwritten buffer */
            if (__builtin_expect(need_readback, 0)) {
                std::memcpy(DW8_PTR(lock_va), real_ptr, lock_bytes);
            }

            wr32(ppdata_va, lock_va);
            return hr_u32(D3D_OK);
        }
    }

    /* Fallback path if >16,383 objects are simultaneously live */
    ObjEntry e;
    if (!lookup_entry(buf_va, &e) || !e.ptr) return hr_u32(D3DERR_INVALIDCALL);

    void *real_ptr = nullptr;
    HRESULT hr = D3DERR_INVALIDCALL;
    uint32_t total_len = e.length_bytes;

    if (e.kind == DW8_D3D9_KIND_VBUFFER) {
        IDirect3DVertexBuffer9 *vb = static_cast<IDirect3DVertexBuffer9 *>(e.ptr);
        if (total_len == 0) {
            D3DVERTEXBUFFER_DESC d{};
            if (SUCCEEDED(vb->GetDesc(&d))) {
                total_len = d.Size;
                e.usage = d.Usage;
            }
        }
        hr = vb->Lock(offset, size, &real_ptr, flags);
    } else if (e.kind == DW8_D3D9_KIND_IBUFFER) {
        IDirect3DIndexBuffer9 *ib = static_cast<IDirect3DIndexBuffer9 *>(e.ptr);
        if (total_len == 0) {
            D3DINDEXBUFFER_DESC d{};
            if (SUCCEEDED(ib->GetDesc(&d))) {
                total_len = d.Size;
                e.usage = d.Usage;
            }
        }
        hr = ib->Lock(offset, size, &real_ptr, flags);
    } else {
        return hr_u32(D3DERR_INVALIDCALL);
    }

    if (FAILED(hr)) return hr_u32(hr);

    uint32_t lock_bytes = size;
    if (lock_bytes == 0) {
        lock_bytes = (offset < total_len) ? (total_len - offset) : total_len;
    }
    if (lock_bytes == 0) lock_bytes = 64u;

    uint32_t sva = 0;
    bool ever_unlocked = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        LockShadow &ls = get_or_create_shadow_locked(buf_va, 0);
        sva = ensure_shadow_buf(ls, lock_bytes);
        if (!sva) {
            if (e.kind == DW8_D3D9_KIND_VBUFFER) static_cast<IDirect3DVertexBuffer9 *>(e.ptr)->Unlock();
            else static_cast<IDirect3DIndexBuffer9 *>(e.ptr)->Unlock();
            return hr_u32(E_OUTOFMEMORY);
        }

        ls.real_ptr = real_ptr;
        ls.linear_size = lock_bytes;
        ls.flags = flags;
        ls.locked = true;
        ever_unlocked = ls.ever_unlocked;
    }

    if (real_ptr && ever_unlocked &&
        !(flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) &&
        !(e.usage & D3DUSAGE_WRITEONLY)) {
        std::memcpy(DW8_PTR(sva), real_ptr, lock_bytes);
    }

    wr32(ppdata_va, sva);
    return hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_buf_unlock(uint32_t buf_va) {
    DxvkDeviceLockGuard dev_lock;
    if (ObjSlot *s = lookup_slot(buf_va)) {
        uint32_t slot_idx = static_cast<uint32_t>(s - g_obj_slots);
        std::lock_guard<std::recursive_mutex> slk(g_slot_stripes[slot_idx & (kSlotStripes - 1u)]);
        uint32_t cur_gtag = __atomic_load_n(
            reinterpret_cast<const uint32_t *>(DW8_PTR(buf_va + 0x18u)),
            __ATOMIC_ACQUIRE);
        if (__builtin_expect(cur_gtag != 0u &&
                             s->tag.load(std::memory_order_acquire) == cur_gtag &&
                             s->va.load(std::memory_order_relaxed) == buf_va, 1)) {
            IUnknown *u = s->ptr.load(std::memory_order_relaxed);
            if (!u) return hr_u32(D3D_OK);

            bool popped_extra = false;
            ExtraBufLock el{};
            if (__builtin_expect(g_extra_buf_lock_count.load(std::memory_order_acquire) != 0u, 0)) {
                std::lock_guard<std::mutex> elk(g_extra_locks_mtx);
                auto eit = g_extra_buf_locks.find(buf_va);
                if (eit != g_extra_buf_locks.end() && !eit->second.empty()) {
                    el = eit->second.back();
                    eit->second.pop_back();
                    if (eit->second.empty()) g_extra_buf_locks.erase(eit);
                    g_extra_buf_lock_count.fetch_sub(1u, std::memory_order_relaxed);
                    popped_extra = true;
                }
            }
            if (__builtin_expect(popped_extra, 0)) {
                if (!(el.flags & D3DLOCK_READONLY) && el.real_ptr && el.lock_va && el.linear_size > 0u) {
                    std::memcpy(el.real_ptr, DW8_PTR(el.lock_va), el.linear_size);
                    s->buf_ever_unlocked = 1u;
                }
                if (el.shadow_va) dw8_heap_free(el.shadow_va);
            } else if (s->buf_locked != 0u) {
                if (s->buf_locked == 1u && s->buf_real_ptr && s->buf_lock_va && s->buf_linear_size > 0u) {
                    std::memcpy(s->buf_real_ptr, DW8_PTR(s->buf_lock_va), s->buf_linear_size);
                    s->buf_ever_unlocked = 1u;
                }
                s->buf_locked   = 0u;
                s->buf_real_ptr = nullptr;
            }
            if (s->kind == DW8_D3D9_KIND_VBUFFER) {
                return hr_u32(static_cast<IDirect3DVertexBuffer9 *>(u)->Unlock());
            } else if (s->kind == DW8_D3D9_KIND_IBUFFER) {
                return hr_u32(static_cast<IDirect3DIndexBuffer9 *>(u)->Unlock());
            }
            return hr_u32(D3D_OK);
        }
    }

    ObjEntry e;
    if (!lookup_entry(buf_va, &e) || !e.ptr) return hr_u32(D3D_OK);

    void    *real_ptr = nullptr;
    uint32_t shadow_va = 0;
    uint32_t linear_size = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_shadows.find(make_lock_key(buf_va, 0));
        if (it != g_shadows.end() && it->second.locked) {
            LockShadow &ls = it->second;
            if (!(ls.flags & D3DLOCK_READONLY) && ls.real_ptr && ls.shadow_va && ls.linear_size > 0) {
                real_ptr    = ls.real_ptr;
                shadow_va   = ls.shadow_va;
                linear_size = ls.linear_size;
                ls.ever_unlocked = true;
            }
            ls.locked = false;
            ls.real_ptr = nullptr;
        }
    }

    if (linear_size > 0) {
        std::memcpy(real_ptr, DW8_PTR(shadow_va), linear_size);
    }

    if (e.kind == DW8_D3D9_KIND_VBUFFER) {
        return hr_u32(static_cast<IDirect3DVertexBuffer9 *>(e.ptr)->Unlock());
    } else if (e.kind == DW8_D3D9_KIND_IBUFFER) {
        return hr_u32(static_cast<IDirect3DIndexBuffer9 *>(e.ptr)->Unlock());
    }
    return hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_buf_get_desc(uint32_t buf_va, uint32_t desc_va) {
    ObjEntry e;
    if (!lookup_entry(buf_va, &e) || !e.ptr || !desc_va) return hr_u32(D3DERR_INVALIDCALL);
    if (e.kind == DW8_D3D9_KIND_VBUFFER) {
        D3DVERTEXBUFFER_DESC d{};
        HRESULT hr = static_cast<IDirect3DVertexBuffer9 *>(e.ptr)->GetDesc(&d);
        if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(desc_va), &d, sizeof(d));
        return hr_u32(hr);
    } else if (e.kind == DW8_D3D9_KIND_IBUFFER) {
        D3DINDEXBUFFER_DESC d{};
        HRESULT hr = static_cast<IDirect3DIndexBuffer9 *>(e.ptr)->GetDesc(&d);
        if (SUCCEEDED(hr)) std::memcpy(DW8_PTR(desc_va), &d, sizeof(d));
        return hr_u32(hr);
    }
    return hr_u32(D3DERR_INVALIDCALL);
}

/* ============================================================================
 * IDirect3DStateBlock9 & IDirect3DQuery9
 * ============================================================================ */
uint32_t dw8_dxvk_sb_capture(uint32_t sb_va) {
    IDirect3DStateBlock9 *sb = lookup_as<IDirect3DStateBlock9>(sb_va);
    return sb ? hr_u32(sb->Capture()) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_sb_apply(uint32_t sb_va) {
    IDirect3DStateBlock9 *sb = lookup_as<IDirect3DStateBlock9>(sb_va);
    return sb ? hr_u32(sb->Apply()) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_query_issue(uint32_t q_va, uint32_t flags) {
    IDirect3DQuery9 *q = lookup_as<IDirect3DQuery9>(q_va);
    return q ? hr_u32(q->Issue(flags)) : hr_u32(D3D_OK);
}

uint32_t dw8_dxvk_query_get_data(uint32_t q_va, uint32_t data_va, uint32_t size, uint32_t flags) {
    IDirect3DQuery9 *q = lookup_as<IDirect3DQuery9>(q_va);
    if (!q) return hr_u32(S_OK);
    void *dst = (data_va && size) ? DW8_PTR(data_va) : nullptr;
    return hr_u32(q->GetData(dst, size, flags));
}

} /* extern "C" */

#endif /* DW8_ENABLE_DXVK_NATIVE */
