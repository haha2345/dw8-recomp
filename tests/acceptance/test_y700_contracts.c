/*
 * tests/acceptance/test_y700_contracts.c
 *
 * Independent black-box acceptance & regression test suite for dw8-recomp.
 * Tests public C APIs from SPEC.md §4:
 *   1. runtime/hooks/dw8_hooks.h   (pattern scan, Clean Hook, weak _orig fallback)
 *   2. runtime/core/mem.h          (<0x80000000 boundary, TLSF, MADV_DONTNEED,
 *                                   640 MiB streaming pool when M2 present)
 *      runtime/win32/archive_vfs.h (archive VFS path & volume normalization)
 *   3. runtime/sim/y700_sim.h      (183-ext allowlist, 9 NO blocklist, Heap[2]
 *                                   14.24 MiB & no MUTABLE_FORMAT, QF[1] QFOT,
 *                                   io_uring EACCES & >=0x80000000 fault injection)
 *   4. y700_extra_dump sysfs mock  (battery_c < 36.0 C, skin_c < 40.0 C,
 *      & Oryon 2+6 topology         power_w < 7.0 W thresholds; M4 dw8_sched /
 *                                   dw8_telemetry hooks when present)
 */
#define _POSIX_C_SOURCE 200809L

#include "dw8_hooks.h"
#include "y700_sim.h"
#include "mem.h"
#include "archive_vfs.h"
#ifdef DW8_HAVE_M4_SCHED_TELEMETRY
#include "dw8_sched.h"
#include "dw8_telemetry.h"
#endif

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;
static int g_pending = 0;

#define T_CHECK(cond, fmt, ...) do { \
    if (cond) { \
        ++g_pass; \
        printf("[PASS] " fmt "\n", ##__VA_ARGS__); \
    } else { \
        ++g_fail; \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

#define T_PENDING(fmt, ...) do { \
    ++g_pending; \
    printf("[PENDING] " fmt "\n", ##__VA_ARGS__); \
} while (0)

/* ---- Weak _orig fallback targets for black-box hook tests ---- */
static int g_orig_a_hits = 0;
static int g_hook_a_hits = 0;
static int g_orig_b_hits = 0;
static int g_hook_b_hits = 0;

DW8_WEAK_ORIG void L_00402000_orig(CPU *c) {
    (void)c;
    ++g_orig_a_hits;
}

static void hook_ktgl_shadow(CPU *c) {
    (void)c;
    ++g_hook_a_hits;
}

DW8_WEAK_ORIG void L_00403000_orig(CPU *c) {
    (void)c;
    ++g_orig_b_hits;
}

static void hook_ktgl_post(CPU *c) {
    (void)c;
    ++g_hook_b_hits;
}

/* -------------------------------------------------------------------------
 * 1. dw8_hooks: pattern scan + Clean Hook + _orig weak-symbol fallback
 * ------------------------------------------------------------------------- */
static void test_hooks_contract(void) {
    printf("\n--- [1/4] Testing dw8_hooks pattern scan & _orig fallback ---\n");
    T_CHECK(dw8_mem_init() == 0, "dw8_mem_init succeeded");
    T_CHECK(dw8_mem_commit(0x00401000u, 0x4000u, DW8_PROT_RWX) == 0,
            "Committed guest .text pages [0x00401000, 0x00405000)");

    /* Place pattern inside .text */
    const uint8_t pat[] = { 0x55u, 0x8Bu, 0xECu, 0x81u, 0xECu, 0x44u, 0x11u, 0x00u, 0x00u, 0x53u };
    memcpy(DW8_PTR(0x00402010u), pat, sizeof(pat));

    /* Exact match */
    uint32_t va = dw8_pattern_scan(0x00401000u, 0x00405000u, pat, "xxxxxxxxxx");
    T_CHECK(va == 0x00402010u, "dw8_pattern_scan exact match -> 0x%08X", va);

    /* Wildcard '?' match with corrupted wildcard bytes */
    uint8_t pat_wild[sizeof(pat)];
    memcpy(pat_wild, pat, sizeof(pat));
    pat_wild[5] = 0xAAu;
    pat_wild[6] = 0xBBu;
    va = dw8_pattern_scan(0x00401000u, 0x00405000u, pat_wild, "xxxxx??xxx");
    T_CHECK(va == 0x00402010u, "dw8_pattern_scan wildcard 'xxxxx??xxx' -> 0x%08X", va);

    /* Boundary clamping: range [0x00000000, 0xFFFFFFFF) clamps safely to .text/.rdata */
    va = dw8_pattern_scan(0x00000000u, 0xFFFFFFFFu, pat_wild, "xxxxx??xxx");
    T_CHECK(va == 0x00402010u, "dw8_pattern_scan clamps out-of-range bounds safely");

    /* Miss returns 0 */
    const uint8_t missing[] = { 0xDEu, 0xADu, 0xC0u, 0xDEu };
    va = dw8_pattern_scan(0x00401000u, 0x00405000u, missing, "xxxx");
    T_CHECK(va == 0u, "dw8_pattern_scan returns 0 on pattern miss");

    /* Hook registration & _orig fallback */
    dw8_hooks_reset();
    T_CHECK(dw8_hooks_count() == 0u, "dw8_hooks_reset clears hook table");

    dw8_lifted_fn orig_a = L_00402000_orig;
    dw8_lifted_fn orig_b = L_00403000_orig;
    T_CHECK(dw8_register_hook("ktgl_shadow", 0x00402000u, hook_ktgl_shadow, &orig_a) == 0,
            "Registered hook 'ktgl_shadow'");
    T_CHECK(dw8_register_hook("ktgl_post", 0x00403000u, hook_ktgl_post, &orig_b) == 0,
            "Registered hook 'ktgl_post'");
    T_CHECK(dw8_hooks_count() == 2u, "dw8_hooks_count == 2");

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    unsetenv("DW8_FORCE_ORIG");
    unsetenv("DW8_DISABLE_HOOK_KTGL_SHADOW");
    unsetenv("DW8_DISABLE_HOOK_KTGL_POST");

    dw8_resolve_hook(0x00402000u, L_00402000_orig)(&cpu);
    dw8_resolve_hook(0x00403000u, L_00403000_orig)(&cpu);
    T_CHECK(g_hook_a_hits == 1 && g_orig_a_hits == 0 &&
            g_hook_b_hits == 1 && g_orig_b_hits == 0,
            "Active hooks invoked before fallback toggles");

    /* Selective disable via DW8_DISABLE_HOOK_<NAME>=1 */
    setenv("DW8_DISABLE_HOOK_KTGL_SHADOW", "1", 1);
    T_CHECK(dw8_hook_is_disabled("ktgl_shadow") == 1 &&
            dw8_hook_is_disabled("ktgl_post") == 0,
            "DW8_DISABLE_HOOK_KTGL_SHADOW=1 selectively disables ktgl_shadow");
    dw8_resolve_hook(0x00402000u, L_00402000_orig)(&cpu);
    dw8_resolve_hook(0x00403000u, L_00403000_orig)(&cpu);
    T_CHECK(g_hook_a_hits == 1 && g_orig_a_hits == 1 &&
            g_hook_b_hits == 2 && g_orig_b_hits == 0,
            "Selective disable routed ktgl_shadow to _orig while ktgl_post remained active");
    unsetenv("DW8_DISABLE_HOOK_KTGL_SHADOW");

    /* Global DW8_FORCE_ORIG=1 fallback */
    setenv("DW8_FORCE_ORIG", "1", 1);
    dw8_resolve_hook(0x00402000u, L_00402000_orig)(&cpu);
    dw8_resolve_hook(0x00403000u, L_00403000_orig)(&cpu);
    T_CHECK(g_hook_a_hits == 1 && g_orig_a_hits == 2 &&
            g_hook_b_hits == 2 && g_orig_b_hits == 1,
            "DW8_FORCE_ORIG=1 routed all hooks to _orig weak fallbacks");
    unsetenv("DW8_FORCE_ORIG");

    dw8_hooks_reset();
}

/* -------------------------------------------------------------------------
 * 2. Guest Memory <0x80000000, TLSF, MADV_DONTNEED, 640 MiB pool & Fault Inj
 * ------------------------------------------------------------------------- */
static void test_memory_and_vfs_contract(int strict_gate1) {
    printf("\n--- [2/4] Testing <0x80000000 memory, TLSF, MADV_DONTNEED, fault injection & VFS ---\n");
    T_CHECK(DW8_HEAP_BASE == 0x10000000u && DW8_HEAP_END == 0x80000000u,
            "Guest heap VA partition strictly bounded below 0x80000000");

    uint32_t p1 = dw8_heap_alloc(64u, 1);
    uint32_t p2 = dw8_heap_alloc(512u * 1024u, 0); /* >= 256 KiB triggers MADV_DONTNEED on free */
    uint32_t p3 = dw8_heap_alloc(512u * 1024u, 0);
    uint32_t p4 = dw8_heap_alloc(4096u, 1);
    T_CHECK(p1 != 0u && p2 != 0u && p3 != 0u && p4 != 0u,
            "Allocated 4 TLSF guest heap blocks");
    T_CHECK((p1 & 0xFu) == 0u && (p2 & 0xFu) == 0u && (p3 & 0xFu) == 0u && (p4 & 0xFu) == 0u,
            "All guest heap allocations are 16-byte aligned");
    T_CHECK(p1 < 0x80000000u && p2 < 0x80000000u && p3 < 0x80000000u && p4 < 0x80000000u,
            "All allocated guest pointers < 0x80000000");
    T_CHECK(dw8_heap_size(p2) >= 512u * 1024u, "dw8_heap_size reports >= requested size");

    /* Write pattern & test realloc */
    memset(DW8_PTR(p1), 0x5Au, 64u);
    uint32_t p1_big = dw8_heap_realloc(p1, 256u, 1);
    T_CHECK(p1_big != 0u && p1_big < 0x80000000u, "dw8_heap_realloc succeeded < 0x80000000");
    int preserved = 1;
    for (size_t i = 0; i < 64u; ++i) {
        if (((const uint8_t *)DW8_PTR(p1_big))[i] != 0x5Au) { preserved = 0; break; }
    }
    T_CHECK(preserved, "dw8_heap_realloc preserved original 64-byte payload");

    /* Free adjacent large blocks to exercise boundary-tag coalescing + MADV_DONTNEED */
    T_CHECK(dw8_heap_free(p2) == 1, "Freed large block p2 (512 KiB)");
    T_CHECK(dw8_heap_free(p3) == 1, "Freed adjacent large block p3 (512 KiB)");
    dw8_heap_stats_t st;
    dw8_heap_get_stats(&st);
    T_CHECK(st.coalesce_merges >= 1ULL, "Boundary-tag coalescing merged adjacent free blocks (merges=%llu)",
            (unsigned long long)st.coalesce_merges);
    T_CHECK(st.dontneed_calls >= 1ULL && st.dontneed_bytes >= 512ULL * 1024ULL,
            "MADV_DONTNEED cold-page reclamation invoked (calls=%llu, bytes=%llu)",
            (unsigned long long)st.dontneed_calls, (unsigned long long)st.dontneed_bytes);

    T_CHECK(dw8_heap_free(p1_big) == 1 && dw8_heap_free(p4) == 1, "Freed remaining blocks");

    /* Reject oversized allocation exceeding < 0x80000000 boundary */
    uint32_t too_big = dw8_heap_alloc(0x78000000u, 0);
    T_CHECK(too_big == 0u, "Oversized allocation (> 2 GiB guest boundary) rejected cleanly");

    /* Fault injection checks: io_uring EACCES & addr_2gb */
    setenv("DW8_Y700_SIM", "1", 1);
    setenv("DW8_Y700_SIM_FAULT_INJECT", "io_uring,addr_2gb", 1);
    errno = 0;
    int io_rc = dw8_y700_sim_fault_io_uring();
    T_CHECK(io_rc == -1 && errno == EACCES,
            "io_uring fault injection returns -1 / errno=EACCES (got rc=%d errno=%d)", io_rc, errno);

    errno = 0;
    T_CHECK(dw8_y700_sim_check_guest_addr(0x7FFF0000ULL, 0x1000ULL) == 0,
            "Guest addr < 0x80000000 accepted");
    errno = 0;
    T_CHECK(dw8_y700_sim_check_guest_addr(0x80000000ULL, 4096ULL) == -1 && errno == ENOMEM,
            "Guest addr == 0x80000000 rejected with ENOMEM");
    errno = 0;
    T_CHECK(dw8_y700_sim_check_guest_addr(0x7FFFFFF0ULL, 64ULL) == -1 && errno == ENOMEM,
            "Guest range crossing 0x80000000 rejected with ENOMEM");

    /* archive_vfs black-box path normalization & safety */
    T_CHECK(dw8_archive_is_archive_path("DW8_Pack.part02.rar") == 1 &&
            dw8_archive_is_archive_path("DW8_Pack.zip.001") == 1 &&
            dw8_archive_is_archive_path("Launch.exe") == 0,
            "dw8_archive_is_archive_path detects RAR/ZIP archives and rejects .exe");

    char first_vol[256] = {0};
    T_CHECK(dw8_archive_normalize_first_volume("/tmp/DW8.part3.rar", first_vol, sizeof(first_vol)) == 0 &&
            strcmp(first_vol, "/tmp/DW8.part1.rar") == 0,
            "dw8_archive_normalize_first_volume (.part3.rar -> .part1.rar)");
    T_CHECK(dw8_archive_normalize_first_volume("/tmp/DW8.zip.004", first_vol, sizeof(first_vol)) == 0 &&
            strcmp(first_vol, "/tmp/DW8.zip.001") == 0,
            "dw8_archive_normalize_first_volume (.zip.004 -> .zip.001)");
    T_CHECK(dw8_archive_is_mounted() == 0, "dw8_archive_is_mounted == 0 initially");
    char arc_err[128] = {0};
    T_CHECK(dw8_archive_mount("/nonexistent/dw8_missing.rar", arc_err, sizeof(arc_err)) != 0,
            "dw8_archive_mount rejects missing archive cleanly");

#ifdef DW8_HAVE_M2_STREAM_POOL
    (void)strict_gate1;
    /* M2 640 MiB streaming isolation pool [0x58000000, 0x80000000) + level transition */
    T_CHECK(DW8_TLSF_BASE == 0x10000000u && DW8_TLSF_END == 0x58000000u &&
            DW8_STREAM_POOL_BASE == 0x58000000u && DW8_STREAM_POOL_END == 0x80000000u,
            "Memory partition: 1,152 MiB TLSF [0x10000000..0x58000000) + 640 MiB stream [0x58000000..0x80000000)");

    uint32_t sp1 = dw8_stream_pool_alloc(1024u * 1024u, 1);
    uint32_t sp2 = dw8_stream_pool_alloc(2u * 1024u * 1024u, 0);
    T_CHECK(sp1 >= DW8_STREAM_POOL_BASE && sp1 < DW8_STREAM_POOL_END &&
            sp2 >= DW8_STREAM_POOL_BASE && sp2 < DW8_STREAM_POOL_END,
            "640 MiB streaming pool allocations strictly inside [0x58000000, 0x80000000): sp1=0x%08X sp2=0x%08X",
            sp1, sp2);
    T_CHECK(dw8_stream_pool_size(sp1) >= 1024u * 1024u, "dw8_stream_pool_size >= requested");
    T_CHECK(dw8_stream_pool_free(sp1) == 1 && dw8_stream_pool_free(sp2) == 1,
            "Freed 640 MiB streaming pool allocations");

    dw8_mem_on_level_transition();
    dw8_mem_gov_stats_t gov_st;
    dw8_mem_get_gov_stats(&gov_st);
    T_CHECK(gov_st.stream_dontneed_calls >= 1ULL && gov_st.stream_dontneed_bytes >= 1024ULL * 1024ULL,
            "dw8_mem_on_level_transition reclaimed cold pages via MADV_DONTNEED (calls=%llu, bytes=%llu)",
            (unsigned long long)gov_st.stream_dontneed_calls,
            (unsigned long long)gov_st.stream_dontneed_bytes);
    T_CHECK(dw8_mem_check_guest_range(0x7FFF0000ULL, 0x1000ULL) == 0 &&
            dw8_mem_check_guest_range(0x80000000ULL, 0x1000ULL) != 0,
            "dw8_mem_check_guest_range enforces < 0x80000000 boundary");
#else
    if (strict_gate1) {
        T_CHECK(0, "M2 640 MiB streaming pool (dw8_stream_pool_alloc / dw8_mem_on_level_transition) missing from mem.h");
    } else {
        T_PENDING("M2 640 MiB streaming pool & dw8_mem_on_level_transition() not yet landed in mem.h");
    }
#endif
}

/* -------------------------------------------------------------------------
 * 3. DW8_Y700_SIM Vulkan 1.4 contract (183 allowlist, 9 NO, Heap[2], QFOT)
 * ------------------------------------------------------------------------- */
static void test_y700_sim_vulkan_contract(void) {
    printf("\n--- [3/4] Testing DW8_Y700_SIM Vulkan 1.4 / Adreno 840 contract ---\n");
    dw8_y700_sim_reset();
    const char *allow_path = getenv("DW8_Y700_SIM_ALLOWLIST");
    dw8_y700_sim_init(allow_path);

    T_CHECK(dw8_y700_sim_get_allowlist_count() == 183u,
            "Allowlist count == 183 (got %zu)", dw8_y700_sim_get_allowlist_count());
    T_CHECK(dw8_y700_sim_get_blocklist_count() == 9u,
            "Blocklist count == 9 (got %zu)", dw8_y700_sim_get_blocklist_count());

    const char *allowed[] = {
        "VK_QCOM_tile_memory_heap",
        "VK_KHR_dynamic_rendering_local_read",
        "VK_KHR_maintenance5",
        "VK_GOOGLE_display_timing",
        "VK_EXT_swapchain_maintenance1",
        "VK_EXT_fragment_density_map",
        "VK_EXT_fragment_density_map2"
    };
    T_CHECK(dw8_y700_sim_check_device_extensions(7u, allowed) == 0,
            "All 7 core Y700 extensions accepted by 183-ext allowlist");

    /* Disable strict abort temporarily to probe negative contracts cleanly */
    dw8_y700_sim_set_strict_abort(0);

    const char *no_list[9] = {
        "VK_EXT_shader_object",
        "VK_KHR_swapchain_maintenance1",
        "VK_EXT_present_timing",
        "VK_KHR_present_wait",
        "VK_KHR_present_wait2",
        "VK_EXT_extended_dynamic_state3",
        "VK_KHR_maintenance8",
        "VK_EXT_attachment_feedback_loop_layout",
        "VK_KHR_unified_image_layouts"
    };
    int all_no_rejected = 1;
    for (size_t i = 0; i < 9u; ++i) {
        if (dw8_y700_sim_check_device_extension(no_list[i]) == 0) {
            fprintf(stderr, "  [ERR] NO-list extension was NOT rejected: %s\n", no_list[i]);
            all_no_rejected = 0;
        }
    }
    T_CHECK(all_no_rejected, "All 9 Y700 NO-list Vulkan extensions rejected");
    T_CHECK(dw8_y700_sim_check_device_extension("VK_NV_ray_tracing") != 0,
            "Unlisted extension VK_NV_ray_tracing rejected");

    /* Heap[2] 14.24 MiB & no MUTABLE_FORMAT_BIT + memoryTypeBits = 0x0201 */
    uint32_t mem_bits = 0u;
    T_CHECK(dw8_y700_sim_check_image_create(
                0u,
                DW8_Y700_VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM,
                37u, 3040u, 1904u, &mem_bits) == 0 &&
            mem_bits == DW8_Y700_MEMTYPE_BITS_ATTACH_QCOM,
            "3040x1904 TILE_MEMORY_BIT_QCOM without MUTABLE_FORMAT yields memTypeBits=0x%04X (Type[0]|Type[9])",
            mem_bits);
    T_CHECK(dw8_y700_sim_check_image_create(
                DW8_Y700_VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                DW8_Y700_VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | DW8_Y700_VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM,
                37u, 3040u, 1904u, &mem_bits) != 0,
            "TILE_MEMORY_BIT_QCOM + VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT rejected");

    T_CHECK(dw8_y700_sim_tile_heap_alloc(DW8_Y700_TILE_HEAP_BYTES, 10u) == 0,
            "Heap[2] exact 14.24 MiB (14929920 B) allocation allowed");
    T_CHECK(dw8_y700_sim_tile_heap_alloc(1ULL, 10u) != 0,
            "Heap[2] > 14.24 MiB overflow rejected");
    dw8_y700_sim_tile_heap_free(DW8_Y700_TILE_HEAP_BYTES);
    T_CHECK(dw8_y700_sim_tile_heap_used() == 0ULL, "Heap[2] freed to 0 B");

    /* QF[1] -> QF[0] QFOT zero Graphics stage bit check */
    T_CHECK(dw8_y700_sim_check_qfot_barrier(1u, 0u, (1ULL << 11) /* TRANSFER */, (1ULL << 7)) == 0,
            "QF[1]->QF[0] TRANSFER_BIT QFOT barrier accepted");
    const uint64_t bad_stages[] = {
        (1ULL << 1),  /* DRAW_INDIRECT */
        (1ULL << 2),  /* VERTEX_INPUT */
        (1ULL << 3),  /* VERTEX_SHADER */
        (1ULL << 7),  /* FRAGMENT_SHADER */
        (1ULL << 8),  /* EARLY_FRAGMENT_TESTS */
        (1ULL << 9),  /* LATE_FRAGMENT_TESTS */
        (1ULL << 10), /* COLOR_ATTACHMENT_OUTPUT */
        (1ULL << 15)  /* ALL_GRAPHICS */
    };
    int qfot_ok = 1;
    for (size_t i = 0; i < sizeof(bad_stages) / sizeof(bad_stages[0]); ++i) {
        if (dw8_y700_sim_check_qfot_barrier(1u, 0u, bad_stages[i], (1ULL << 7)) == 0) {
            qfot_ok = 0;
        }
    }
    T_CHECK(qfot_ok, "QF[1]->QF[0] QFOT rejects all Graphics stage bits");

    dw8_y700_sim_reset();
    dw8_y700_sim_set_strict_abort(1);
}

/* -------------------------------------------------------------------------
 * 4. Mock y700_extra_dump Sysfs, Thermal Thresholds & Oryon 2+6 Pinning
 * ------------------------------------------------------------------------- */
static int mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_mock_node(const char *root, const char *rel, const char *content) {
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", root, rel);
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", full);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        if (mkdir_p(dir) != 0) return -1;
    }
    FILE *fp = fopen(full, "w");
    if (!fp) return -1;
    fputs(content, fp);
    fclose(fp);
    return 0;
}

static int read_mock_double_scaled(const char *root, const char *rel, double scale, double *out) {
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", root, rel);
    FILE *fp = fopen(full, "r");
    if (!fp) return -1;
    double raw = 0.0;
    int ok = (fscanf(fp, "%lf", &raw) == 1);
    fclose(fp);
    if (!ok) return -1;
    *out = raw * scale;
    return 0;
}

typedef struct {
    double battery_c;
    double skin_c;
    double power_w;
    int    throttle_needed;
} mock_telemetry_sample_t;

static int parse_mock_y700_sysfs(const char *root, mock_telemetry_sample_t *out) {
    double batt = 0.0, s_front = 0.0, s_back = 0.0, s_user = 0.0;
    double v_uv = 0.0, i_ua = 0.0, p_uw = 0.0;
    if (read_mock_double_scaled(root, "class/thermal/thermal_zone67/temp", 0.001, &batt) != 0) return -1;
    if (read_mock_double_scaled(root, "class/thermal/thermal_zone60/temp", 0.001, &s_front) != 0) return -1;
    if (read_mock_double_scaled(root, "class/thermal/thermal_zone61/temp", 0.001, &s_back) != 0) return -1;
    if (read_mock_double_scaled(root, "class/thermal/thermal_zone65/temp", 0.001, &s_user) != 0) return -1;
    if (read_mock_double_scaled(root, "class/power_supply/battery/voltage_now", 1.0, &v_uv) != 0) return -1;
    if (read_mock_double_scaled(root, "class/power_supply/battery/current_now", 1.0, &i_ua) != 0) return -1;
    if (read_mock_double_scaled(root, "class/power_supply/battery/power_now", 1.0, &p_uw) != 0) return -1;

    double skin_max = s_front;
    if (s_back > skin_max) skin_max = s_back;
    if (s_user > skin_max) skin_max = s_user;

    double p_vi = fabs(v_uv * i_ua) / 1e12;
    double p_direct = fabs(p_uw) / 1e6;
    out->battery_c = batt;
    out->skin_c = skin_max;
    out->power_w = (p_direct > 0.01) ? p_direct : p_vi;
    out->throttle_needed = (out->battery_c >= 36.0 || out->skin_c >= 40.0 || out->power_w >= 7.0) ? 1 : 0;
    return 0;
}

static void test_telemetry_and_sched_contract(int strict_gate1) {
    printf("\n--- [4/4] Testing y700_extra_dump sysfs telemetry & Oryon 2+6 topology ---\n");

    /* Verify simulated Oryon 2+6 topology & sysfs via y700_sim */
    dw8_y700_sim_topo_t topo;
    T_CHECK(dw8_y700_sim_get_topology(&topo) == 0 &&
            topo.online_cpus == 8u &&
            topo.prime_mask == 0xC0u &&
            topo.perf_mask == 0x3Fu &&
            topo.silver_mask == 0x00u &&
            topo.prime_max_khz == 4608000u &&
            topo.perf_max_khz == 3628800u,
            "Oryon 2+6 topology: online=8, prime=0xC0 (4.61 GHz), perf=0x3F (3.63 GHz), silver=0x00");

    /* Verify Oryon 2+6 thread-role mask partition invariants */
    const uint32_t mask_main   = 0x80u; /* CPU 7 */
    const uint32_t mask_render = 0x40u; /* CPU 6 */
    const uint32_t mask_vkenc  = 0x20u; /* CPU 5 */
    const uint32_t mask_vcomp  = 0x1Eu; /* CPU 1..4 */
    const uint32_t mask_bg     = 0x01u; /* CPU 0 */
    T_CHECK((mask_main | mask_render | mask_vkenc | mask_vcomp | mask_bg) == 0xFFu &&
            (mask_main & mask_render) == 0u &&
            ((mask_main | mask_render) == topo.prime_mask) &&
            ((mask_vkenc | mask_vcomp | mask_bg) == topo.perf_mask),
            "Oryon 2+6 core masks disjoint and partition 0xFF (Prime=0xC0, Perf=0x3F)");

    /* Create real mock sysfs filesystem matching y700_extra_dump/sys/thermal_power_kgsl.txt */
    char mock_root[] = "/tmp/dw8_mock_sysfs_XXXXXX";
    T_CHECK(mkdtemp(mock_root) != NULL, "Created mock y700_extra_dump sysfs dir: %s", mock_root);

    /* Nominal workload: battery 31.2 C (<36), skin max 34.8 C (<40), power 5.40 W (<7) */
    write_mock_node(mock_root, "class/thermal/thermal_zone67/temp", "31200\n");
    write_mock_node(mock_root, "class/thermal/thermal_zone60/temp", "34100\n");
    write_mock_node(mock_root, "class/thermal/thermal_zone61/temp", "34800\n");
    write_mock_node(mock_root, "class/thermal/thermal_zone65/temp", "34500\n");
    write_mock_node(mock_root, "class/power_supply/battery/voltage_now", "3995000\n");
    write_mock_node(mock_root, "class/power_supply/battery/current_now", "1351689\n");
    write_mock_node(mock_root, "class/power_supply/battery/power_now", "5400000\n");
    write_mock_node(mock_root, "class/power_supply/battery/status", "Discharging\n");
    write_mock_node(mock_root, "class/kgsl/kgsl-3d0/gpu_model", "Adreno840v2\n");
    write_mock_node(mock_root, "class/kgsl/kgsl-3d0/gpubusy", "412000 1000000\n");

    mock_telemetry_sample_t s_nom = {0};
    T_CHECK(parse_mock_y700_sysfs(mock_root, &s_nom) == 0 &&
            fabs(s_nom.battery_c - 31.2) < 0.05 &&
            fabs(s_nom.skin_c - 34.8) < 0.05 &&
            fabs(s_nom.power_w - 5.40) < 0.05 &&
            s_nom.throttle_needed == 0,
            "Mock y700_extra_dump nominal state: batt=%.2f C (<36), skin=%.2f C (<40), power=%.2f W (<7)",
            s_nom.battery_c, s_nom.skin_c, s_nom.power_w);

    /* Overload state: battery 36.4 C, skin 40.3 C, power 7.45 W */
    write_mock_node(mock_root, "class/thermal/thermal_zone67/temp", "36400\n");
    write_mock_node(mock_root, "class/thermal/thermal_zone61/temp", "40300\n");
    write_mock_node(mock_root, "class/power_supply/battery/power_now", "7450000\n");
    mock_telemetry_sample_t s_hot = {0};
    T_CHECK(parse_mock_y700_sysfs(mock_root, &s_hot) == 0 &&
            s_hot.battery_c >= 36.0 && s_hot.skin_c >= 40.0 &&
            s_hot.power_w >= 7.0 && s_hot.throttle_needed == 1,
            "Mock y700_extra_dump overload state detected (>=36 C / >=40 C / >=7 W)");

    /* Also verify y700_sim dynamic thermal node reporting */
    dw8_y700_sim_set_thermal_state(33500u, 37200u, 6100000ULL);
    char sbuf[64] = {0};
    T_CHECK(dw8_y700_sim_read_sysfs("/sys/class/thermal/thermal_zone67/temp", sbuf, sizeof(sbuf)) == 0 &&
            atoi(sbuf) == 33500,
            "y700_sim thermal_zone67/temp tracks 33500 mC (33.5 C < 36.0 C)");
    T_CHECK(dw8_y700_sim_read_sysfs("/sys/class/power_supply/battery/power_now", sbuf, sizeof(sbuf)) == 0 &&
            strtoull(sbuf, NULL, 10) == 6100000ULL,
            "y700_sim battery/power_now tracks 6100000 uW (6.1 W < 7.0 W)");

    /* Cleanup mock sysfs tree */
    char rm_cmd[600];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", mock_root);
    int rm_rc = system(rm_cmd);
    (void)rm_rc;

#ifdef DW8_HAVE_M4_SCHED_TELEMETRY
    (void)strict_gate1;
    /* M4 dw8_sched Oryon 2+6 pinning masks & ADPF */
    T_CHECK(dw8_sched_init() == 0, "dw8_sched_init succeeded");
    dw8_cpu_topo_t sched_topo;
    dw8_sched_get_topology(&sched_topo);
    T_CHECK(sched_topo.prime_mask == DW8_ORYON_MASK_PRIME &&
            sched_topo.perf_mask == DW8_ORYON_MASK_PERF &&
            sched_topo.total_online == 8,
            "dw8_sched Oryon 2+6 topology: prime=0x%02X perf=0x%02X online=%d",
            sched_topo.prime_mask, sched_topo.perf_mask, sched_topo.total_online);
    T_CHECK(dw8_sched_get_role_cpu_mask(DW8_THREAD_MAIN) == 0x80u &&
            dw8_sched_get_role_cpu_mask(DW8_THREAD_RENDER) == 0x40u &&
            dw8_sched_get_role_cpu_mask(DW8_THREAD_VK_ENC) == 0x20u &&
            dw8_sched_get_role_cpu_mask(DW8_THREAD_VCOMP) == 0x1Eu &&
            dw8_sched_get_role_cpu_mask(DW8_THREAD_VFS) == 0x1Eu &&
            dw8_sched_get_role_cpu_mask(DW8_THREAD_FFMPEG) == 0x1Eu &&
            dw8_sched_get_role_cpu_mask(DW8_THREAD_RUMBLE) == 0x01u &&
            dw8_sched_get_role_cpu_mask(DW8_THREAD_TELEMETRY) == 0x01u,
            "dw8_sched Oryon 2+6 pinning masks exact (Main=0x80, Render=0x40, VkEnc=0x20, Workers=0x1E, BG=0x01)");
    T_CHECK(dw8_sched_target_ns_for_fps(60) == 13333333LL,
            "dw8_sched 60 FPS ADPF budget == 13,333,333 ns (120 Hz 2:1 pacing)");

    dw8_rumble_push(1200u, 2400u, 50u);
    dw8_rumble_event_t rev;
    T_CHECK(dw8_rumble_pop(&rev) == 1 && rev.left_motor == 1200u && rev.right_motor == 2400u &&
            dw8_rumble_pop(&rev) == 0,
            "dw8_rumble lock-free ring push/pop verified");

    /* M4 dw8_telemetry parser & thermal governor against y700_sim sysfs nodes */
    T_CHECK(dw8_telemetry_init() == 0, "dw8_telemetry_init succeeded");
    dw8_telemetry_snapshot_t tsnap;

    dw8_y700_sim_set_thermal_state(31200u, 34800u, 5400000ULL);
    T_CHECK(dw8_telemetry_poll_once(&tsnap) == 0 &&
            fabsf(tsnap.battery_temp_c - 31.2f) < 0.05f &&
            fabsf(tsnap.skin_max_c - 34.8f) < 0.05f &&
            fabsf(tsnap.power_w - 5.4f) < 0.1f &&
            tsnap.governor.level == DW8_THERM_LEVEL_NORMAL &&
            tsnap.governor.enable_drs_sgsr == 0,
            "dw8_telemetry nominal (<36 C, <40 C, <7 W): batt=%.2f C skin=%.2f C pwr=%.2f W level=NORMAL",
            tsnap.battery_temp_c, tsnap.skin_max_c, tsnap.power_w);

    dw8_y700_sim_set_thermal_state(35200u, 38800u, 7200000ULL);
    T_CHECK(dw8_telemetry_poll_once(&tsnap) == 0 &&
            tsnap.governor.level == DW8_THERM_LEVEL_ELEVATED &&
            tsnap.governor.enable_fdm_32x32 == 1 &&
            tsnap.governor.enable_drs_sgsr == 0,
            "dw8_telemetry elevated (>=35 C / >7 W): governor enables 32x32 FDM, keeps native 3040x1904");

    dw8_y700_sim_set_thermal_state(36100u, 40200u, 7600000ULL);
    T_CHECK(dw8_telemetry_poll_once(&tsnap) == 0 &&
            tsnap.governor.level == DW8_THERM_LEVEL_CRITICAL &&
            tsnap.governor.enable_fdm_32x32 == 1 &&
            tsnap.governor.enable_drs_sgsr == 1,
            "dw8_telemetry critical (>=36 C / >=40 C): governor triggers DRS+SGSR2 thermal fallback");

    dw8_telemetry_shutdown();
    dw8_sched_shutdown();
#else
    if (strict_gate1) {
        T_CHECK(0, "M4 runtime/sched/dw8_sched.h & dw8_telemetry.h missing (required for Gate 1)");
    } else {
        T_PENDING("M4 runtime/sched/dw8_sched.h & dw8_telemetry.h not yet landed");
    }
#endif
}

int main(int argc, char **argv) {
    int strict_gate1 = 1;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--stage0") == 0) {
            strict_gate1 = 0;
        } else if (strcmp(argv[i], "--gate1") == 0) {
            strict_gate1 = 1;
        }
    }

    printf("======================================================================\n");
    printf("  DW8-Recomp Black-Box Acceptance Contracts (mode=%s)\n",
           strict_gate1 ? "gate1" : "stage0");
    printf("======================================================================\n");

    test_hooks_contract();
    test_memory_and_vfs_contract(strict_gate1);
    test_y700_sim_vulkan_contract();
    test_telemetry_and_sched_contract(strict_gate1);

    dw8_mem_shutdown();

    printf("\n=== Acceptance Contract Summary: PASS=%d FAIL=%d PENDING=%d ===\n",
           g_pass, g_fail, g_pending);
    return (g_fail == 0) ? 0 : 1;
}
