/*
 * tests/host_surface_lease_test.cpp
 *
 * Links directly against production runtime/sched/dw8_surface_lease.c
 * (zero Android NDK dependency). Verifies:
 *   1. Exact 4-state transitions (UNBOUND, BOUND_ACTIVE, RETIRING, DESTROYED)
 *   2. Exact stale predicate: gen != active_bound_gen || active_bound_gen == 0
 *   3. Deferred retirement: old_win released ONLY after ref_count==0 && active_presents==0
 *   4. Bounded 15 ms drain wait against a stalled presenter
 *   5. 1,000 concurrent jitter/destroy/rebind cycles under ASan+UBSan and TSan
 *      with 0 UAF / 0 race / 0 leak / 0 lock-order inversion,
 *      Host p99 < 2.0 ms and max <= 15.0 ms.
 */
#include "runtime/sched/dw8_surface_lease.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

struct FakeWindow {
    std::atomic<int> refcount{1};
    std::atomic<int> acquires{0};
    std::atomic<int> releases{0};
    std::atomic<bool> destroyed{false};
    uint32_t id = 0;

    explicit FakeWindow(uint32_t win_id) : id(win_id) {}
};

static std::atomic<int> g_uaf_violations{0};

static void fake_acquire(void *ptr) {
    auto *w = static_cast<FakeWindow *>(ptr);
    if (!w || w->destroyed.load(std::memory_order_acquire)) {
        g_uaf_violations.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    int prev = w->refcount.fetch_add(1, std::memory_order_acq_rel);
    if (prev <= 0) {
        g_uaf_violations.fetch_add(1, std::memory_order_relaxed);
    }
    w->acquires.fetch_add(1, std::memory_order_relaxed);
}

static void fake_release(void *ptr) {
    auto *w = static_cast<FakeWindow *>(ptr);
    if (!w || w->destroyed.load(std::memory_order_acquire)) {
        g_uaf_violations.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    w->releases.fetch_add(1, std::memory_order_relaxed);
    int prev = w->refcount.fetch_sub(1, std::memory_order_acq_rel);
    if (prev <= 0) {
        g_uaf_violations.fetch_add(1, std::memory_order_relaxed);
    } else if (prev == 1) {
        w->destroyed.store(true, std::memory_order_release);
    }
}

static dw8_surface_lease_ops_t make_ops() {
    dw8_surface_lease_ops_t ops{};
    ops.acquire = fake_acquire;
    ops.release = fake_release;
    return ops;
}

static void test_four_state_machine_and_stale_predicate() {
    g_uaf_violations.store(0);
    dw8_surface_lease_init(make_ops());

    assert(dw8_surface_lease_get_state() == DW8_SURFACE_STATE_UNBOUND);
    assert(dw8_android_get_active_bound_gen() == 0u);
    assert(dw8_android_is_surface_gen_stale(0u) == 1);
    assert(dw8_android_is_surface_gen_stale(1u) == 1);

    uint32_t w = 0, h = 0;
    assert(dw8_android_get_leased_window_size(&w, &h) == 0);

    FakeWindow winA(1), winB(2);
    uint32_t genA = 0, genB = 0;
    double drain_ms = 0.0;

    // UNBOUND -> BOUND_ACTIVE
    assert(dw8_surface_lease_set_window(&winA, 3040, 1904, &genA, &drain_ms) == 1);
    assert(dw8_surface_lease_get_state() == DW8_SURFACE_STATE_BOUND_ACTIVE);
    assert(genA > 0u);
    assert(dw8_android_get_active_bound_gen() == genA);
    assert(dw8_android_is_surface_gen_stale(genA) == 0);
    assert(dw8_android_is_surface_gen_stale(genA + 1u) == 1);
    assert(dw8_android_get_leased_window_size(&w, &h) == 1 && w == 3040 && h == 1904);

    // Hold a non-present lease on A, then rebind to B (old_win stays in RETIRING queue)
    dw8_window_lease_t leaseA{};
    assert(dw8_android_acquire_native_window(&leaseA) == 1);
    assert(leaseA.win == &winA && leaseA.generation == genA && leaseA.valid == 1);

    // Hot rebind A -> B while A still has ref_count == 1
    assert(dw8_surface_lease_set_window(&winB, 2280, 1428, &genB, &drain_ms) == 1);
    assert(dw8_surface_lease_get_state() == DW8_SURFACE_STATE_BOUND_ACTIVE);
    assert(genB > genA);
    assert(dw8_android_get_active_bound_gen() == genB);
    // Strict predicate: A is stale, B is NOT stale
    assert(dw8_android_is_surface_gen_stale(genA) == 1);
    assert(dw8_android_is_surface_gen_stale(genB) == 0);
    assert(dw8_surface_lease_get_retired_count() == 1u);
    // Owner ref for A MUST still be held (refcount == 2: caller's test ref + lease + owner = 3 before release)
    assert(!winA.destroyed.load());
    assert(winA.releases.load() == 0);

    // Releasing leaseA now drops ref_count to 0 and releases owner ref for A
    dw8_android_release_native_window(&leaseA);
    assert(leaseA.valid == 0 && leaseA.win == nullptr && leaseA.generation == 0u);
    dw8_surface_lease_pump_retired();
    assert(dw8_surface_lease_get_retired_count() == 0u);
    assert(winA.acquires.load() == winA.releases.load());
    assert(winA.refcount.load() == 1); // only our local FakeWindow owner ref remains

    // Hold a present lease on B, detach to NULL -> enters RETIRING until present ends
    dw8_window_lease_t presB{};
    assert(dw8_android_acquire_window_for_present(&presB) == 1);
    assert(presB.win == &winB && presB.generation == genB);

    std::atomic<bool> detach_done{false};
    std::thread detacher([&]() {
        uint32_t g = 0;
        double d = 0.0;
        assert(dw8_surface_lease_set_window(nullptr, 0, 0, &g, &d) == 1);
        detach_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(!detach_done.load());
    assert(dw8_surface_lease_get_state() == DW8_SURFACE_STATE_RETIRING);
    assert(dw8_android_is_surface_gen_stale(genB) == 1);
    assert(dw8_android_get_active_bound_gen() == 0u);

    dw8_android_release_window_after_present(&presB);
    detacher.join();
    dw8_surface_lease_pump_retired();
    assert(dw8_surface_lease_get_state() == DW8_SURFACE_STATE_UNBOUND);
    assert(dw8_surface_lease_get_retired_count() == 0u);
    assert(winB.acquires.load() == winB.releases.load());
    assert(winB.refcount.load() == 1);

    // DESTROYED is terminal
    dw8_surface_lease_destroy_all();
    assert(dw8_surface_lease_get_state() == DW8_SURFACE_STATE_DESTROYED);
    assert(dw8_surface_lease_set_window(&winA, 3040, 1904, &genA, &drain_ms) == 0);
    dw8_window_lease_t after_destroy{};
    assert(dw8_android_acquire_native_window(&after_destroy) == 0);
    assert(dw8_android_acquire_window_for_present(&after_destroy) == 0);
    assert(g_uaf_violations.load() == 0);

    std::printf("[surface_lease] PASS four_state_machine_and_stale_predicate\n");
}

static void test_bounded_drain_timeout() {
    g_uaf_violations.store(0);
    dw8_surface_lease_init(make_ops());

    FakeWindow win(99);
    uint32_t gen = 0;
    double drain_ms = 0.0;
    assert(dw8_surface_lease_set_window(&win, 3040, 1904, &gen, &drain_ms) == 1);

    dw8_window_lease_t stalled{};
    assert(dw8_android_acquire_window_for_present(&stalled) == 1);

    auto t0 = std::chrono::steady_clock::now();
    assert(dw8_surface_lease_set_window(nullptr, 0, 0, &gen, &drain_ms) == 1);
    auto t1 = std::chrono::steady_clock::now();
    double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // Must not release while stalled present holds lease
    assert(dw8_surface_lease_get_retired_count() == 1u);
    assert(win.releases.load() == 0);
    // Bounded around 15 ms (allow modest non-RT VM scheduler overshoot for stall test only)
    assert(elapsed_ms >= 13.0 && elapsed_ms <= 45.0);

    dw8_android_release_window_after_present(&stalled);
    dw8_surface_lease_pump_retired();
    assert(dw8_surface_lease_get_retired_count() == 0u);
    assert(win.acquires.load() == win.releases.load());
    assert(win.refcount.load() == 1);

    dw8_surface_lease_destroy_all();
    assert(g_uaf_violations.load() == 0);
    std::printf("[surface_lease] PASS bounded_drain_timeout (drain_ms=%.3f, elapsed_ms=%.3f)\n",
                drain_ms, elapsed_ms);
}

static void test_concurrent_1000_jitter_cycles() {
    g_uaf_violations.store(0);
    dw8_surface_lease_init(make_ops());

    constexpr int kCycles = 1000;
    constexpr int kReaderThreads = 4;
    std::vector<std::unique_ptr<FakeWindow>> windows;
    windows.reserve(kCycles);
    for (int i = 0; i < kCycles; ++i) {
        windows.push_back(std::make_unique<FakeWindow>(static_cast<uint32_t>(i + 1)));
    }

    std::atomic<bool> stop_readers{false};
    std::atomic<uint64_t> total_acquires{0};
    std::atomic<uint64_t> total_presents{0};

    std::vector<std::thread> readers;
    readers.reserve(kReaderThreads);
    for (int t = 0; t < kReaderThreads; ++t) {
        readers.emplace_back([&, t]() {
            uint64_t local_acq = 0;
            uint64_t local_pres = 0;
            while (!stop_readers.load(std::memory_order_acquire)) {
                if ((t % 2) == 0) {
                    dw8_window_lease_t lease{};
                    if (dw8_android_acquire_native_window(&lease)) {
                        auto *w = static_cast<FakeWindow *>(lease.win);
                        if (w->destroyed.load(std::memory_order_acquire) ||
                            w->refcount.load(std::memory_order_acquire) <= 1) {
                            g_uaf_violations.fetch_add(1, std::memory_order_relaxed);
                        }
                        local_acq++;
                        dw8_android_release_native_window(&lease);
                    }
                } else {
                    dw8_window_lease_t lease{};
                    if (dw8_android_acquire_window_for_present(&lease)) {
                        auto *w = static_cast<FakeWindow *>(lease.win);
                        if (w->destroyed.load(std::memory_order_acquire) ||
                            w->refcount.load(std::memory_order_acquire) <= 1) {
                            g_uaf_violations.fetch_add(1, std::memory_order_relaxed);
                        }
                        local_pres++;
                        // Simulate very short present critical section
                        std::this_thread::yield();
                        dw8_android_release_window_after_present(&lease);
                    }
                }
            }
            total_acquires.fetch_add(local_acq, std::memory_order_relaxed);
            total_presents.fetch_add(local_pres, std::memory_order_relaxed);
        });
    }

    std::vector<double> drain_samples;
    drain_samples.reserve(kCycles);
    uint32_t prev_gen = 0;

    for (int i = 0; i < kCycles; ++i) {
        uint32_t gen = 0;
        double drain_ms = 0.0;
        int ok = dw8_surface_lease_set_window(windows[i].get(), 3040, 1904, &gen, &drain_ms);
        assert(ok == 1);
        assert(gen > prev_gen);
        if (prev_gen > 0) {
            assert(dw8_android_is_surface_gen_stale(prev_gen) == 1);
        }
        assert(dw8_android_is_surface_gen_stale(gen) == 0);
        prev_gen = gen;
        drain_samples.push_back(drain_ms);

        if ((i % 7) == 0) {
            dw8_surface_lease_set_app_paused(1);
            dw8_surface_lease_set_app_paused(0);
        }
        if ((i % 13) == 0) {
            double detach_ms = 0.0;
            uint32_t detach_gen = 0;
            assert(dw8_surface_lease_set_window(nullptr, 0, 0, &detach_gen, &detach_ms) == 1);
            assert(dw8_android_is_surface_gen_stale(gen) == 1);
            drain_samples.push_back(detach_ms);
        }
        if ((i % 16) == 0) {
            dw8_surface_lease_pump_retired();
        }
    }

    stop_readers.store(true, std::memory_order_release);
    for (auto &th : readers) th.join();

    dw8_surface_lease_destroy_all();
    assert(dw8_surface_lease_get_retired_count() == 0u);
    assert(g_uaf_violations.load() == 0);

    for (const auto &w : windows) {
        assert(w->acquires.load() == w->releases.load());
        assert(w->refcount.load() == 1);
        assert(!w->destroyed.load());
    }

    std::sort(drain_samples.begin(), drain_samples.end());
    size_t n = drain_samples.size();
    double p50 = drain_samples[n / 2];
    size_t p99_idx = std::min(n - 1, (n * 99) / 100);
    double p99 = drain_samples[p99_idx];
    double max_ms = drain_samples.back();

    std::printf("[surface_lease] CONCURRENT 1000x: samples=%zu acq=%llu pres=%llu "
                "p50=%.4fms p99=%.4fms max=%.4fms uaf=%d\n",
                n,
                static_cast<unsigned long long>(total_acquires.load()),
                static_cast<unsigned long long>(total_presents.load()),
                p50, p99, max_ms, g_uaf_violations.load());

    assert(p99 < 2.0);
    assert(max_ms <= 15.0);
    std::printf("[surface_lease] PASS concurrent_1000_jitter_cycles\n");
}

static void test_same_handle_resize_inplace() {
    g_uaf_violations.store(0);
    dw8_surface_lease_init(make_ops());

    FakeWindow win(77);
    uint32_t gen0 = 0, gen1 = 0, gen2 = 0;
    double drain_ms = 0.0;
    assert(dw8_surface_lease_set_window(&win, 3040, 1904, &gen0, &drain_ms) == 1);
    assert(gen0 > 0u);

    // Concurrent readers while same-handle resize happens repeatedly
    std::atomic<bool> stop{false};
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            uint32_t rw = 0, rh = 0;
            (void)dw8_android_get_leased_window_size(&rw, &rh);
            dw8_window_lease_t lease{};
            if (dw8_android_acquire_native_window(&lease)) {
                assert(lease.win == &win && lease.generation == gen0);
                dw8_android_release_native_window(&lease);
            }
        }
    });

    for (int i = 0; i < 64; ++i) {
        uint32_t tw = (i % 2 == 0) ? 2280u : 1904u;
        uint32_t th = (i % 2 == 0) ? 1428u : 3040u;
        uint32_t g = 0;
        double d = -1.0;
        assert(dw8_surface_lease_set_window(&win, tw, th, &g, &d) == 1);
        assert(g == gen0); // MUST keep same generation (in-place resize, no retire!)
        assert(d == 0.0);
        assert(dw8_surface_lease_get_retired_count() == 0u);
        assert(dw8_android_is_surface_gen_stale(gen0) == 0);
        uint32_t qw = 0, qh = 0;
        assert(dw8_android_get_leased_window_size(&qw, &qh) == 1);
        assert(qw == tw && qh == th);
    }

    stop.store(true, std::memory_order_release);
    reader.join();

    // Final single resize check
    assert(dw8_surface_lease_set_window(&win, 3040, 1904, &gen1, &drain_ms) == 1);
    assert(gen1 == gen0 && dw8_surface_lease_get_retired_count() == 0u);
    assert(dw8_surface_lease_set_window(nullptr, 0, 0, &gen2, &drain_ms) == 1);
    assert(win.acquires.load() == win.releases.load());
    assert(win.refcount.load() == 1);

    dw8_surface_lease_destroy_all();
    assert(g_uaf_violations.load() == 0);
    std::printf("[surface_lease] PASS same_handle_resize_inplace (gen=%u preserved)\n", gen0);
}

int main() {
    test_four_state_machine_and_stale_predicate();
    test_bounded_drain_timeout();
    test_same_handle_resize_inplace();
    test_concurrent_1000_jitter_cycles();
    std::printf("[surface_lease] ALL TESTS PASS\n");
    return 0;
}
