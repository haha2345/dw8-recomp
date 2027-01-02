/*
 * tests/test_x86_function.cpp
 *
 * Standalone C++20 contract & fault-injection test for runtime/x86_librecomp/x86_function.hpp
 */
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct alignas(64) CPU {
    union { uint64_t eax_slot; uint32_t eax; };
    union { uint64_t ecx_slot; uint32_t ecx; };
    union { uint64_t edx_slot; uint32_t edx; };
    union { uint64_t ebx_slot; uint32_t ebx; };
    union { uint64_t esp_slot; uint32_t esp; };
    union { uint64_t ebp_slot; uint32_t ebp; };
    union { uint64_t esi_slot; uint32_t esi; };
    union { uint64_t edi_slot; uint32_t edi; };
    uint32_t eip;
    uint32_t df_sign;
    alignas(16) uint8_t xmm[8][16];
    double fpu_st[8];
    uint16_t fpu_cw, fpu_sw, fpu_tw;
    uint8_t fpu_top;
};

static uint8_t* g_guest_mem_base = nullptr;

#include "../runtime/x86_librecomp/x86_function.hpp"

struct Vec3 {
    float x, y, z;
};

static void set_test_env(const char* k, const char* v) {
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

static uint32_t Hook_CdeclSum(int32_t a, int32_t b, const char* opt_tag) noexcept {
    const int32_t bonus = (opt_tag != nullptr) ? static_cast<int32_t>(std::strlen(opt_tag)) : 100;
    return static_cast<uint32_t>(a + b + bonus);
}
X86_CDECL_HOOK(00401000, Hook_CdeclSum)

static uint64_t Hook_StdcallMul64(uint32_t lo, uint64_t scale) noexcept {
    return static_cast<uint64_t>(lo) * scale;
}
X86_STDCALL_HOOK(00402000, Hook_StdcallMul64)

static float Hook_ThiscallStep(CPU* c, x86::GuestPtr<Vec3> self, float dt) noexcept {
    x86::guest_stack_var<Vec3, CPU> scratch(c, g_guest_mem_base);
    assert((scratch.guest_va() & 0xFu) == 0u);
    Vec3* v = self.get(g_guest_mem_base);
    assert(v != nullptr);
    scratch->x = v->x + dt * 2.0f;
    v->x = scratch->x;
    return v->x;
}
X86_THISCALL_HOOK(00403000, Hook_ThiscallStep)

static int32_t Hook_FastcallMixed(int32_t reg_ecx, float stack_f, uint32_t reg_edx, uint64_t stack_u64) noexcept {
    return reg_ecx + static_cast<int32_t>(reg_edx) + static_cast<int32_t>(stack_f) + static_cast<int32_t>(stack_u64);
}
X86_FASTCALL_HOOK(00404000, Hook_FastcallMixed)

extern "C" void __imp__L_00405000(CPU* c) {
    const uint32_t ret = x86::detail::rd32_unaligned(g_guest_mem_base, c->esp);
    c->eax = 0xCAFEBABEu;
    c->esp += 4u;
    c->eip = ret;
}
static uint32_t Hook_ToggleTest() noexcept { return 0x11112222u; }
X86_DEFINE_HOOK_TOGGLEABLE(::x86::X86CC::Stdcall, 00405000, TOGGLE_DEMO, Hook_ToggleTest)

int main() {
    std::vector<uint8_t> arena(1u << 20, 0);
    g_guest_mem_base = arena.data();

    CPU cpu{};
    cpu.esp = 0x00080000u;

    {
        const uint32_t esp0 = cpu.esp;
        const uint32_t r = x86::GuestCall<x86::X86CC::Cdecl, uint32_t(int32_t, int32_t, const char*)>(
            &cpu, g_guest_mem_base, L_00401000, 12, 30, static_cast<const char*>(nullptr));
        assert(r == 142u);
        assert(cpu.esp == esp0);
    }

    {
        const uint32_t esp0 = cpu.esp;
        const uint64_t r = x86::GuestCall<x86::X86CC::Stdcall, uint64_t(uint32_t, uint64_t)>(
            &cpu, g_guest_mem_base, L_00402000, 0x10000000u, 0x25ull);
        assert(r == 0x250000000ull);
        assert(cpu.edx == 0x2u && cpu.eax == 0x50000000u);
        assert(cpu.esp == esp0);
    }

    {
        const uint32_t vec_va = 0x00010000u;
        auto* host_vec = reinterpret_cast<Vec3*>(g_guest_mem_base + vec_va);
        *host_vec = Vec3{10.5f, 1.0f, 2.0f};
        const uint32_t esp0 = cpu.esp;
        const float r = x86::GuestCall<x86::X86CC::Thiscall, float(x86::GuestPtr<Vec3>, float)>(
            &cpu, g_guest_mem_base, L_00403000, x86::GuestPtr<Vec3>{vec_va}, 3.25f);
        assert(std::fabs(r - 17.0f) < 1e-5f);
        assert(std::fabs(host_vec->x - 17.0f) < 1e-5f);
        assert(cpu.esp == esp0);
    }

    {
        const uint32_t esp0 = cpu.esp;
        const int32_t r = x86::GuestCall<x86::X86CC::Fastcall, int32_t(int32_t, float, uint32_t, uint64_t)>(
            &cpu, g_guest_mem_base, L_00404000, 100, 25.0f, 300u, 75ull);
        assert(r == 500);
        assert(cpu.esp == esp0);
    }

    {
        set_test_env("DW8_DISABLE_HOOK_TOGGLE_DEMO", "1");
        const uint32_t esp0 = cpu.esp;
        const uint32_t r = x86::GuestCall<x86::X86CC::Stdcall, uint32_t()>(
            &cpu, g_guest_mem_base, L_00405000);
        assert(r == 0xCAFEBABEu);
        assert(cpu.esp == esp0);
    }

    std::printf("[PASS] x86_function.hpp C++20 4-convention ABI & stack-balance suite (5/5 green)\n");
    return 0;
}
