#pragma once

#if !defined(_WIN64)
#error "hwbp requires 64-bit windows"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace hwbp {

enum class trigger : uint8_t {
    execute    = 0b00,
    write      = 0b01,
    read_write = 0b11,
};

enum class width : uint8_t {
    byte1 = 1,
    byte2 = 2,
    byte4 = 4,
    byte8 = 8,
};

enum class status : uint8_t {
    ok = 0,
    invalid_address,
    unaligned_address,
    invalid_width,
    no_free_slot,
    veh_failed,
    context_failed,
};

using callback_fn = void (*)(PCONTEXT ctx, void* user_data);

namespace detail {

constexpr uint32_t k_max_slots = 4;
constexpr DWORD k_eflags_rf = 0x10000;

constexpr uint64_t encode_len(width w) noexcept {
    // intel sdm vol 3b table 17-2: 00=1B, 01=2B, 10=8B, 11=4B
    switch (w) {
        case width::byte1: return 0b00;
        case width::byte2: return 0b01;
        case width::byte4: return 0b11;
        case width::byte8: return 0b10;
    }
    return 0b00;
}

inline void set_dr_reg(CONTEXT& ctx, uint32_t slot, uintptr_t addr) noexcept {
    switch (slot) {
        case 0: ctx.Dr0 = addr; break;
        case 1: ctx.Dr1 = addr; break;
        case 2: ctx.Dr2 = addr; break;
        case 3: ctx.Dr3 = addr; break;
        default: break;
    }
}

inline void set_dr7_slot(uint64_t& dr7, uint32_t slot, trigger cond, width w) noexcept {
    dr7 &= ~(0x3ULL << (slot * 2));
    dr7 &= ~(0xFULL << (16 + slot * 4));

    dr7 |= (1ULL << (slot * 2));
    uint64_t rw = static_cast<uint64_t>(cond) & 0x3ULL;
    uint64_t len = encode_len(w) & 0x3ULL;
    dr7 |= (rw << (16 + slot * 4));
    dr7 |= (len << (18 + slot * 4));
}

inline void clear_dr7_slot(uint64_t& dr7, uint32_t slot) noexcept {
    dr7 &= ~(0x3ULL << (slot * 2));
    dr7 &= ~(0xFULL << (16 + slot * 4));
}

struct slot_entry {
    std::atomic<bool> active{false};
    std::atomic<uint32_t> in_flight{0};
    uintptr_t address = 0;
    trigger cond = trigger::execute;
    width len = width::byte1;
    callback_fn cb = nullptr;
    void* user_data = nullptr;
};

struct state {
    std::mutex writer_mu;
    std::array<slot_entry, k_max_slots> slots{};
    PVOID veh_handle = nullptr;

    static state& instance() noexcept {
        static state s;
        return s;
    }
};

inline bool apply_slot_to_thread(HANDLE thread, uint32_t slot, bool enable,
                                 uintptr_t addr, trigger cond, width w) noexcept {
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(thread, &ctx)) {
        return false;
    }

    if (enable) {
        set_dr_reg(ctx, slot, addr);
        set_dr7_slot(ctx.Dr7, slot, cond, w);
    } else {
        set_dr_reg(ctx, slot, 0);
        clear_dr7_slot(ctx.Dr7, slot);
    }

    return SetThreadContext(thread, &ctx) != FALSE;
}

inline LONG CALLBACK veh_handler(PEXCEPTION_POINTERS info) noexcept {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    auto* ctx = info->ContextRecord;
    uint64_t dr6 = ctx->Dr6 & 0xFULL;
    if (dr6 == 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    auto& st = state::instance();
    bool handled = false;

    for (uint32_t i = 0; i < k_max_slots; ++i) {
        if ((dr6 & (1ULL << i)) == 0) {
            continue;
        }

        auto& s = st.slots[i];
        if (!s.active.load(std::memory_order_acquire)) {
            continue;
        }

        s.in_flight.fetch_add(1, std::memory_order_acq_rel);
        if (s.active.load(std::memory_order_acquire)) {
            auto cb = s.cb;
            auto ud = s.user_data;
            auto cond = s.cond;

            if (cb) {
                cb(ctx, ud);
            }

            if (cond == trigger::execute) {
                // RF suppresses the exec fault for the resumed instruction only
                ctx->EFlags |= k_eflags_rf;
            }
            handled = true;
        }
        s.in_flight.fetch_sub(1, std::memory_order_release);
    }

    return handled ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

inline bool ensure_veh_locked(state& st) noexcept {
    if (st.veh_handle != nullptr) {
        return true;
    }
    st.veh_handle = AddVectoredExceptionHandler(1, veh_handler);
    return st.veh_handle != nullptr;
}

} // namespace detail

inline status install_current_thread(void* address, trigger cond, width w,
                                     callback_fn cb, void* user_data,
                                     uint32_t& out_slot) noexcept {
    if (!address || !cb) {
        return status::invalid_address;
    }

    if (cond == trigger::execute) {
        if (w != width::byte1) {
            return status::invalid_width;
        }
    } else {
        uintptr_t align = static_cast<uintptr_t>(w);
        if ((reinterpret_cast<uintptr_t>(address) & (align - 1)) != 0) {
            return status::unaligned_address;
        }
    }

    auto& st = detail::state::instance();
    std::lock_guard<std::mutex> lk(st.writer_mu);

    if (!detail::ensure_veh_locked(st)) {
        return status::veh_failed;
    }

    uint32_t free_idx = detail::k_max_slots;
    for (uint32_t i = 0; i < detail::k_max_slots; ++i) {
        if (!st.slots[i].active.load(std::memory_order_relaxed)) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == detail::k_max_slots) {
        return status::no_free_slot;
    }

    auto& s = st.slots[free_idx];
    s.address = reinterpret_cast<uintptr_t>(address);
    s.cond = cond;
    s.len = w;
    s.cb = cb;
    s.user_data = user_data;
    s.active.store(true, std::memory_order_release);

    if (!detail::apply_slot_to_thread(GetCurrentThread(), free_idx, true,
                                      s.address, cond, w)) {
        s.active.store(false, std::memory_order_release);
        return status::context_failed;
    }

    out_slot = free_idx;
    return status::ok;
}

inline status remove_current_thread(uint32_t slot) noexcept {
    if (slot >= detail::k_max_slots) {
        return status::invalid_address;
    }

    auto& st = detail::state::instance();
    std::lock_guard<std::mutex> lk(st.writer_mu);

    auto& s = st.slots[slot];
    if (!s.active.load(std::memory_order_relaxed)) {
        return status::ok;
    }

    s.active.store(false, std::memory_order_release);
    detail::apply_slot_to_thread(GetCurrentThread(), slot, false, 0,
                                 trigger::execute, width::byte1);

    while (s.in_flight.load(std::memory_order_acquire) != 0) {
        YieldProcessor();
    }

    s.address = 0;
    s.cb = nullptr;
    s.user_data = nullptr;
    return status::ok;
}

} // namespace hwbp
