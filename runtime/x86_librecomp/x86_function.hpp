/*
 * runtime/x86_librecomp/x86_function.hpp
 *
 * Zero-overhead C++20 compile-time ABI marshaling, RAII guest stack allocation,
 * Host->Guest typed call helper, linker-ODR hook macros, and fail-loudly traps
 * for 32-bit x86 Windows PE static recompilation on 64-bit hosts (ARM64 / x64).
 *
 * Adapted from UnleashedRecomp's ArgTranslator principle for x86-32's four
 * distinct calling conventions (cdecl, stdcall, thiscall, fastcall) and exact
 * caller-clean vs callee-clean ESP stack-balance rules.
 */
#pragma once

#include <array>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>

namespace x86 {

enum class X86CC : uint8_t {
    Cdecl = 0,     // All args on stack; caller cleans args (thunk pops 4B ret addr only)
    Stdcall = 1,   // All args on stack; callee cleans args (thunk pops 4B + stack_bytes)
    Thiscall = 2,  // First <=4B int/ptr ('this') in ECX, rest on stack; callee cleans stack
    Fastcall = 3   // First two <=4B int/ptr args in ECX/EDX, rest on stack; callee cleans stack
};

namespace detail {

inline uint32_t rd32_unaligned(const uint8_t* base, uint32_t va) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, base + va, sizeof(v));
    return v;
}

inline uint64_t rd64_unaligned(const uint8_t* base, uint32_t va) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, base + va, sizeof(v));
    return v;
}

inline void wr32_unaligned(uint8_t* base, uint32_t va, uint32_t v) noexcept {
    std::memcpy(base + va, &v, sizeof(v));
}

inline void wr64_unaligned(uint8_t* base, uint32_t va, uint64_t v) noexcept {
    std::memcpy(base + va, &v, sizeof(v));
}

template <typename CpuT>
inline void push_fpu_return(CpuT* c, double val) noexcept {
    c->fpu_top = static_cast<decltype(c->fpu_top)>((static_cast<int>(c->fpu_top) - 1) & 7);
    if constexpr (requires { c->fpu_st[0]; }) {
        c->fpu_st[c->fpu_top] = val;
    } else {
        c->st[c->fpu_top] = val;
    }
}

template <typename CpuT>
inline double pop_fpu_return(CpuT* c) noexcept {
    double val = 0.0;
    if constexpr (requires { c->fpu_st[0]; }) {
        val = c->fpu_st[c->fpu_top];
    } else {
        val = c->st[c->fpu_top];
    }
    c->fpu_top = static_cast<decltype(c->fpu_top)>((static_cast<int>(c->fpu_top) + 1) & 7);
    return val;
}

inline void normalize_hook_token(const char* src, char* dst, size_t dst_cap) noexcept {
    if (!dst || dst_cap == 0u) return;
    size_t pos = 0u;
    if (src) {
        for (size_t i = 0u; src[i] != '\0' && pos + 1u < dst_cap; ++i) {
            const unsigned char ch = static_cast<unsigned char>(src[i]);
            dst[pos++] = std::isalnum(ch) ? static_cast<char>(std::toupper(ch)) : '_';
        }
    }
    dst[pos] = '\0';
}

inline bool is_hook_disabled_env(const char* hook_name) noexcept {
    const char* force_orig = std::getenv("AOT_FORCE_ORIG");
    if (!force_orig) {
        force_orig = std::getenv("DW8_FORCE_ORIG");
    }
    if (force_orig && force_orig[0] != '\0' && std::strcmp(force_orig, "0") != 0) {
        return true;
    }
    if (!hook_name || !hook_name[0]) {
        return false;
    }
    char norm[64];
    normalize_hook_token(hook_name, norm, sizeof(norm));
    char buf[96];
    std::snprintf(buf, sizeof(buf), "DW8_DISABLE_HOOK_%s", norm);
    const char* v = std::getenv(buf);
    if (v && v[0] != '\0' && std::strcmp(v, "0") != 0) {
        return true;
    }
    std::snprintf(buf, sizeof(buf), "AOT_DISABLE_HOOK_%s", norm);
    v = std::getenv(buf);
    return (v && v[0] != '\0' && std::strcmp(v, "0") != 0);
}

} // namespace detail

/* 32-bit guest virtual address pointer wrapper (null-safe on VA == 0) */
template <typename T>
struct GuestPtr {
    uint32_t va = 0;

    constexpr GuestPtr() noexcept = default;
    constexpr explicit GuestPtr(uint32_t guest_va) noexcept : va(guest_va) {}

    constexpr uint32_t raw() const noexcept { return va; }
    constexpr explicit operator bool() const noexcept { return va != 0u; }

    T* get(uint8_t* base) const noexcept {
        return va ? reinterpret_cast<T*>(base + va) : nullptr;
    }

    const T* get_const(const uint8_t* base) const noexcept {
        return va ? reinterpret_cast<const T*>(base + va) : nullptr;
    }
};

template <typename T>
struct is_guest_ptr : std::false_type {};

template <typename T>
struct is_guest_ptr<GuestPtr<T>> : std::true_type {};

template <typename T>
inline constexpr bool is_guest_ptr_v = is_guest_ptr<std::remove_cvref_t<T>>::value;

/* RAII 16-byte-aligned temporary allocation on the guest thread's x86 stack */
template <typename T, typename CpuT>
class guest_stack_var {
    CpuT* c_;
    uint8_t* base_;
    uint32_t saved_esp_;
    uint32_t va_;

public:
    guest_stack_var(CpuT* c, uint8_t* base) noexcept
        : c_(c), base_(base), saved_esp_(c->esp), va_(0) {
        constexpr uint32_t alloc_bytes = (static_cast<uint32_t>(sizeof(T)) + 15u) & ~15u;
        const uint32_t new_esp = (c_->esp - alloc_bytes) & ~15u;
        assert(new_esp < c_->esp && "guest_stack_var underflowed guest ESP");
        c_->esp = new_esp;
        va_ = new_esp;
        std::memset(base_ + va_, 0, sizeof(T));
        new (base_ + va_) T{};
    }

    ~guest_stack_var() noexcept {
        get()->~T();
        c_->esp = saved_esp_;
    }

    guest_stack_var(const guest_stack_var&) = delete;
    guest_stack_var& operator=(const guest_stack_var&) = delete;

    uint32_t guest_va() const noexcept { return va_; }
    GuestPtr<T> ptr() const noexcept { return GuestPtr<T>{va_}; }
    T* get() const noexcept { return reinterpret_cast<T*>(base_ + va_); }
    T* operator->() const noexcept { return get(); }
    T& operator*() const noexcept { return *get(); }
};

namespace detail {

template <typename CpuT, typename Arg>
consteval bool eligible_for_x86_reg_slot() {
    using U = std::remove_cvref_t<Arg>;
    if constexpr (std::is_same_v<U, CpuT*>) {
        return false;
    } else if constexpr (is_guest_ptr_v<U> || std::is_pointer_v<U>) {
        return true;
    } else if constexpr (std::is_integral_v<U> || std::is_enum_v<U>) {
        return sizeof(U) <= 4;
    } else {
        return false;
    }
}

template <typename CpuT, typename Arg>
consteval uint32_t stack_slot_size_bytes() {
    using U = std::remove_cvref_t<Arg>;
    if constexpr (std::is_same_v<U, CpuT*>) {
        return 0u;
    } else if constexpr (is_guest_ptr_v<U> || std::is_pointer_v<U>) {
        return 4u;
    } else if constexpr (std::is_same_v<U, float>) {
        return 4u;
    } else if constexpr (std::is_same_v<U, double>) {
        return 8u;
    } else if constexpr (std::is_integral_v<U> || std::is_enum_v<U>) {
        return (sizeof(U) <= 4) ? 4u : 8u;
    } else {
        static_assert(sizeof(U) == 0, "Unsupported by-value struct in x86 ABI; pass GuestPtr<T> or T*");
        return 0u;
    }
}

struct ArgLocation {
    int reg_index;        // -1 = host CPU*, 0 = ECX, 1 = EDX, -2 = stack
    uint32_t stack_off;   // Byte offset after 4-byte return address ([ESP + 4 + stack_off])
};

template <X86CC CC, typename CpuT, typename... Args>
struct LayoutPlan {
    std::array<ArgLocation, sizeof...(Args)> locs{};
    uint32_t total_stack_bytes = 0;

    consteval LayoutPlan() {
        if constexpr (sizeof...(Args) > 0) {
            constexpr uint32_t max_regs = (CC == X86CC::Thiscall) ? 1u :
                                          (CC == X86CC::Fastcall) ? 2u : 0u;
            uint32_t regs_used = 0;
            uint32_t stack_cursor = 0;
            uint32_t guest_param_idx = 0;

            auto assign_one = [&]<typename A>(size_t idx, std::type_identity<A>) {
                using U = std::remove_cvref_t<A>;
                if constexpr (std::is_same_v<U, CpuT*>) {
                    locs[idx] = ArgLocation{-1, 0u};
                } else {
                    const bool can_reg = eligible_for_x86_reg_slot<CpuT, U>();
                    const bool take_reg =
                        (CC == X86CC::Thiscall) ? (guest_param_idx == 0u && can_reg && regs_used < max_regs)
                                                : (can_reg && regs_used < max_regs);
                    ++guest_param_idx;
                    if (take_reg) {
                        locs[idx] = ArgLocation{static_cast<int>(regs_used), 0u};
                        ++regs_used;
                    } else {
                        locs[idx] = ArgLocation{-2, stack_cursor};
                        stack_cursor += stack_slot_size_bytes<CpuT, U>();
                    }
                }
            };

            size_t i = 0;
            (assign_one(i++, std::type_identity<Args>{}), ...);
            total_stack_bytes = stack_cursor;
        }
    }
};

template <typename CpuT, typename Arg>
inline Arg decode_single_arg(CpuT* c, uint8_t* base, const ArgLocation& loc) noexcept {
    using U = std::remove_cvref_t<Arg>;
    if constexpr (std::is_same_v<U, CpuT*>) {
        return c;
    } else {
        auto read_u32 = [&]() -> uint32_t {
            if (loc.reg_index == 0) return c->ecx;
            if (loc.reg_index == 1) return c->edx;
            return rd32_unaligned(base, c->esp + 4u + loc.stack_off);
        };

        if constexpr (is_guest_ptr_v<U>) {
            return U{read_u32()};
        } else if constexpr (std::is_pointer_v<U>) {
            const uint32_t va = read_u32();
            return va ? reinterpret_cast<U>(base + va) : nullptr;
        } else if constexpr (std::is_same_v<U, bool>) {
            return (read_u32() & 0xFFu) != 0u;
        } else if constexpr (std::is_same_v<U, float>) {
            const uint32_t bits = read_u32();
            float f = 0.0f;
            std::memcpy(&f, &bits, sizeof(f));
            return f;
        } else if constexpr (std::is_same_v<U, double>) {
            const uint64_t bits = rd64_unaligned(base, c->esp + 4u + loc.stack_off);
            double d = 0.0;
            std::memcpy(&d, &bits, sizeof(d));
            return d;
        } else if constexpr (std::is_enum_v<U>) {
            return static_cast<U>(read_u32());
        } else if constexpr (std::is_integral_v<U> && sizeof(U) <= 4) {
            return static_cast<U>(read_u32());
        } else if constexpr (std::is_integral_v<U> && sizeof(U) == 8) {
            return static_cast<U>(rd64_unaligned(base, c->esp + 4u + loc.stack_off));
        }
    }
}

template <typename CpuT, typename Ret>
inline void write_return_value(CpuT* c, uint8_t* base, Ret val) noexcept {
    using R = std::remove_cvref_t<Ret>;
    if constexpr (is_guest_ptr_v<R>) {
        c->eax = val.raw();
    } else if constexpr (std::is_pointer_v<R>) {
        c->eax = val ? static_cast<uint32_t>(reinterpret_cast<const uint8_t*>(val) - base) : 0u;
    } else if constexpr (std::is_same_v<R, bool>) {
        c->eax = val ? 1u : 0u;
    } else if constexpr (std::is_same_v<R, float> || std::is_same_v<R, double>) {
        push_fpu_return(c, static_cast<double>(val));
    } else if constexpr (std::is_enum_v<R> || (std::is_integral_v<R> && sizeof(R) <= 4)) {
        c->eax = static_cast<uint32_t>(val);
    } else if constexpr (std::is_integral_v<R> && sizeof(R) == 8) {
        const uint64_t u = static_cast<uint64_t>(val);
        c->eax = static_cast<uint32_t>(u & 0xFFFFFFFFull);
        c->edx = static_cast<uint32_t>(u >> 32);
    } else {
        static_assert(sizeof(R) == 0, "Unsupported return type in x86 ABI");
    }
}

template <typename FnPtr>
struct FnTraits;

template <typename Ret, typename... Args>
struct FnTraits<Ret (*)(Args...)> {
    using ReturnType = Ret;
    using ArgsTuple = std::tuple<Args...>;
    static constexpr size_t Arity = sizeof...(Args);
};

template <typename Ret, typename... Args>
struct FnTraits<Ret (*)(Args...) noexcept> : FnTraits<Ret (*)(Args...)> {};

template <X86CC CC, auto HostFn, typename CpuT, typename Ret, typename... Args, size_t... Is>
inline void invoke_thunk_impl(CpuT* c, uint8_t* base, std::index_sequence<Is...>) noexcept {
    static constexpr LayoutPlan<CC, CpuT, Args...> plan{};
    const uint32_t ret_eip = rd32_unaligned(base, c->esp);

    std::tuple<std::remove_cvref_t<Args>...> decoded{
        decode_single_arg<CpuT, std::remove_cvref_t<Args>>(c, base, plan.locs[Is])...
    };

    if constexpr (std::is_void_v<Ret>) {
        std::apply(HostFn, decoded);
    } else {
        Ret r = std::apply(HostFn, decoded);
        write_return_value<CpuT, Ret>(c, base, r);
    }

    if constexpr (CC == X86CC::Cdecl) {
        c->esp += 4u;
    } else {
        c->esp += 4u + plan.total_stack_bytes;
    }
    c->eip = ret_eip;
}

} // namespace detail

/* Entry point invoked by X86_*_HOOK macros */
template <X86CC CC, auto HostFn, typename CpuT>
inline void GuestToHostThunk(CpuT* c, uint8_t* base) noexcept {
    using Traits = detail::FnTraits<decltype(HostFn)>;
    []<typename... Args>(CpuT* cpu, uint8_t* mem, std::type_identity<std::tuple<Args...>>) noexcept {
        detail::invoke_thunk_impl<CC, HostFn, CpuT, typename Traits::ReturnType, Args...>(
            cpu, mem, std::index_sequence_for<Args...>{});
    }(c, base, std::type_identity<typename Traits::ArgsTuple>{});
}

/* Typed Host -> Guest call helper (sets up guest stack/registers and restores ESP on cdecl) */
template <X86CC CC, typename Sig, typename CpuT, typename GuestFn, typename... CallArgs>
inline auto GuestCall(CpuT* c, uint8_t* base, GuestFn&& target_lifted_fn, CallArgs&&... args) noexcept {
    using Traits = detail::FnTraits<Sig*>;
    using Ret = typename Traits::ReturnType;

    return [&]<typename... FormalArgs>(std::type_identity<std::tuple<FormalArgs...>>) noexcept -> Ret {
        static_assert(sizeof...(FormalArgs) == sizeof...(CallArgs), "GuestCall argument count mismatch");
        static constexpr detail::LayoutPlan<CC, CpuT, FormalArgs...> plan{};

        const uint32_t caller_esp = c->esp;
        const uint32_t frame_esp = caller_esp - (4u + plan.total_stack_bytes);
        c->esp = frame_esp;
        detail::wr32_unaligned(base, frame_esp, 0xDEADBEEFu);

        if constexpr (sizeof...(FormalArgs) > 0) {
            auto encode_one = [&]<typename Formal, typename Actual>(size_t idx, Actual&& val) noexcept {
                using U = std::remove_cvref_t<Formal>;
                const auto& loc = plan.locs[idx];
                auto write_u32 = [&](uint32_t v) noexcept {
                    if (loc.reg_index == 0) c->ecx = v;
                    else if (loc.reg_index == 1) c->edx = v;
                    else detail::wr32_unaligned(base, frame_esp + 4u + loc.stack_off, v);
                };

                if constexpr (is_guest_ptr_v<U>) {
                    write_u32(U{std::forward<Actual>(val)}.raw());
                } else if constexpr (std::is_pointer_v<U>) {
                    const auto* p = static_cast<const void*>(val);
                    write_u32(p ? static_cast<uint32_t>(static_cast<const uint8_t*>(p) - base) : 0u);
                } else if constexpr (std::is_same_v<U, float>) {
                    float f = static_cast<float>(val);
                    uint32_t bits = 0;
                    std::memcpy(&bits, &f, sizeof(bits));
                    write_u32(bits);
                } else if constexpr (std::is_same_v<U, double>) {
                    double d = static_cast<double>(val);
                    uint64_t bits = 0;
                    std::memcpy(&bits, &d, sizeof(bits));
                    detail::wr64_unaligned(base, frame_esp + 4u + loc.stack_off, bits);
                } else if constexpr (std::is_integral_v<U> && sizeof(U) == 8) {
                    detail::wr64_unaligned(base, frame_esp + 4u + loc.stack_off, static_cast<uint64_t>(val));
                } else {
                    write_u32(static_cast<uint32_t>(val));
                }
            };

            [&]<size_t... Is>(std::index_sequence<Is...>) noexcept {
                (encode_one.template operator()<FormalArgs>(Is, std::forward<CallArgs>(args)), ...);
            }(std::index_sequence_for<FormalArgs...>{});
        }

        target_lifted_fn(c);

        if constexpr (CC == X86CC::Cdecl) {
            c->esp += plan.total_stack_bytes;
        }
        assert(c->esp == caller_esp && "GuestCall ESP stack-balance invariant violated!");

        if constexpr (std::is_void_v<Ret>) {
            return;
        } else if constexpr (is_guest_ptr_v<Ret>) {
            return Ret{c->eax};
        } else if constexpr (std::is_pointer_v<Ret>) {
            return c->eax ? reinterpret_cast<Ret>(base + c->eax) : nullptr;
        } else if constexpr (std::is_same_v<Ret, bool>) {
            return (c->eax & 0xFFu) != 0u;
        } else if constexpr (std::is_same_v<Ret, float> || std::is_same_v<Ret, double>) {
            return static_cast<Ret>(detail::pop_fpu_return(c));
        } else if constexpr (std::is_enum_v<Ret> || (std::is_integral_v<Ret> && sizeof(Ret) <= 4)) {
            return static_cast<Ret>(c->eax);
        } else if constexpr (std::is_integral_v<Ret> && sizeof(Ret) == 8) {
            return static_cast<Ret>((static_cast<uint64_t>(c->edx) << 32) | c->eax);
        }
    }(std::type_identity<typename Traits::ArgsTuple>{});
}

/* Fail-loudly verification traps (ban silent S_OK / return 0 in verification builds) */
template <typename CpuT>
[[noreturn]] inline void fail_loud_com_slot(CpuT* c, const uint8_t* base,
                                            const char* iface_name, uint32_t slot) noexcept {
    const uint32_t caller_eip = (c && base && c->esp) ? detail::rd32_unaligned(base, c->esp) : 0u;
    std::fprintf(stderr,
                 "[AOT_FAIL_LOUD][NULL_COM_SLOT] iface=%s vtable_slot=%u caller_eip=0x%08X esp=0x%08X\n",
                 iface_name ? iface_name : "UNKNOWN", slot, caller_eip, c ? c->esp : 0u);
    std::fflush(stderr);
    std::abort();
}

template <typename CpuT>
[[noreturn]] inline void fail_loud_import(CpuT* c, const uint8_t* base,
                                          const char* dll_name, const char* sym_name) noexcept {
    const uint32_t caller_eip = (c && base && c->esp) ? detail::rd32_unaligned(base, c->esp) : 0u;
    std::fprintf(stderr,
                 "[AOT_FAIL_LOUD][UNRESOLVED_IMPORT] %s!%s caller_eip=0x%08X esp=0x%08X\n",
                 dll_name ? dll_name : "UNKNOWN.DLL", sym_name ? sym_name : "UNKNOWN",
                 caller_eip, c ? c->esp : 0u);
    std::fflush(stderr);
    std::abort();
}

} // namespace x86

#ifndef AOT_GUEST_MEM_BASE_SYM
#ifdef DW8_MEM_BASE_PTR
#define AOT_GUEST_MEM_BASE_SYM DW8_MEM_BASE_PTR
#else
#define AOT_GUEST_MEM_BASE_SYM g_guest_mem_base
#endif
#endif

#ifndef AOT_HOOK_STRONG_EXPORT
#if defined(__GNUC__) || defined(__clang__)
#define AOT_HOOK_STRONG_EXPORT __attribute__((visibility("default"), used))
#else
#define AOT_HOOK_STRONG_EXPORT
#endif
#endif

#define X86_DEFINE_HOOK_EX(cc_enum, va_hex, host_fn) \
    extern "C" AOT_HOOK_STRONG_EXPORT void L_##va_hex(CPU* c) { \
        ::x86::GuestToHostThunk<cc_enum, &(host_fn)>(c, reinterpret_cast<uint8_t*>(AOT_GUEST_MEM_BASE_SYM)); \
    }

#define X86_CDECL_HOOK(va_hex, host_fn)    X86_DEFINE_HOOK_EX(::x86::X86CC::Cdecl, va_hex, host_fn)
#define X86_STDCALL_HOOK(va_hex, host_fn)  X86_DEFINE_HOOK_EX(::x86::X86CC::Stdcall, va_hex, host_fn)
#define X86_THISCALL_HOOK(va_hex, host_fn) X86_DEFINE_HOOK_EX(::x86::X86CC::Thiscall, va_hex, host_fn)
#define X86_FASTCALL_HOOK(va_hex, host_fn) X86_DEFINE_HOOK_EX(::x86::X86CC::Fastcall, va_hex, host_fn)

#define X86_DEFINE_HOOK_TOGGLEABLE(cc_enum, va_hex, hook_name_token, host_fn) \
    extern "C" void __imp__L_##va_hex(CPU* c); \
    extern "C" AOT_HOOK_STRONG_EXPORT void L_##va_hex(CPU* c) { \
        if (::x86::detail::is_hook_disabled_env(#hook_name_token)) { \
            __imp__L_##va_hex(c); \
            return; \
        } \
        ::x86::GuestToHostThunk<cc_enum, &(host_fn)>(c, reinterpret_cast<uint8_t*>(AOT_GUEST_MEM_BASE_SYM)); \
    }

#define X86_PASSTHROUGH_HOOK_TOGGLEABLE(va_hex, hook_name_token, wrapper_fn) \
    extern "C" void __imp__L_##va_hex(CPU* c); \
    extern "C" AOT_HOOK_STRONG_EXPORT void L_##va_hex(CPU* c) { \
        if (::x86::detail::is_hook_disabled_env(#hook_name_token)) { \
            __imp__L_##va_hex(c); \
            return; \
        } \
        (wrapper_fn)(c, &__imp__L_##va_hex); \
    }

#define X86_FAIL_LOUD_COM_SLOT(cpu_ptr, iface_str, slot_idx) \
    ::x86::fail_loud_com_slot((cpu_ptr), reinterpret_cast<const uint8_t*>(AOT_GUEST_MEM_BASE_SYM), (iface_str), (slot_idx))

#define X86_FAIL_LOUD_IMPORT(cpu_ptr, dll_str, sym_str) \
    ::x86::fail_loud_import((cpu_ptr), reinterpret_cast<const uint8_t*>(AOT_GUEST_MEM_BASE_SYM), (dll_str), (sym_str))
