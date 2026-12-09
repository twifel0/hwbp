#pragma once

#if !defined(_WIN64)
#error "hwbp requires 64-bit windows"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>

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

enum class scope : uint8_t {
    current_thread,
    all_threads,
};

enum class status : uint8_t {
    ok = 0,
    invalid_address,
    unaligned_address,
    invalid_width,
    no_free_slot,
    veh_failed,
    context_failed,
    snapshot_failed,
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
    scope sc = scope::all_threads;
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

inline status apply_slot(uint32_t slot, bool enable, uintptr_t addr,
                         trigger cond, width w, scope sc) noexcept {
    if (!apply_slot_to_thread(GetCurrentThread(), slot, enable, addr, cond, w)) {
        return status::context_failed;
    }

    if (sc == scope::current_thread) {
        return status::ok;
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        if (enable) {
            apply_slot_to_thread(GetCurrentThread(), slot, false, 0,
                                 trigger::execute, width::byte1);
        }
        return status::snapshot_failed;
    }

    DWORD self_pid = GetCurrentProcessId();
    DWORD self_tid = GetCurrentThreadId();

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.dwSize < FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(te.th32OwnerProcessID)) {
                continue;
            }
            if (te.th32OwnerProcessID != self_pid || te.th32ThreadID == self_tid) {
                continue;
            }

            HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                                   FALSE, te.th32ThreadID);
            if (!th) {
                continue;
            }

            if (SuspendThread(th) != static_cast<DWORD>(-1)) {
                apply_slot_to_thread(th, slot, enable, addr, cond, w);
                ResumeThread(th);
            }
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }

    CloseHandle(snap);
    return status::ok;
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
            uintptr_t orig_rip = ctx->Rip;

            if (cb) {
                cb(ctx, ud);
            }

            // dr6 status bits are sticky across exceptions
            ctx->Dr6 &= ~(1ULL << i);

            if (cond == trigger::execute && ctx->Rip == orig_rip) {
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

inline status remove_slot(uint32_t slot) noexcept {
    if (slot >= k_max_slots) {
        return status::invalid_address;
    }

    auto& st = state::instance();
    std::lock_guard<std::mutex> lk(st.writer_mu);

    auto& s = st.slots[slot];
    if (!s.active.load(std::memory_order_relaxed)) {
        return status::ok;
    }

    scope sc = s.sc;
    s.active.store(false, std::memory_order_release);

    status rc = apply_slot(slot, false, 0, trigger::execute, width::byte1, sc);

    while (s.in_flight.load(std::memory_order_acquire) != 0) {
        YieldProcessor();
    }

    s.address = 0;
    s.cb = nullptr;
    s.user_data = nullptr;
    return rc;
}

} // namespace detail

class guard {
public:
    guard() noexcept = default;
    explicit guard(status err) noexcept : status_(err) {}
    guard(uint32_t slot, status st) noexcept : slot_(slot), status_(st), armed_(st == status::ok) {}

    ~guard() { reset(); }

    guard(const guard&) = delete;
    guard& operator=(const guard&) = delete;

    guard(guard&& other) noexcept
        : slot_(other.slot_), status_(other.status_), armed_(other.armed_) {
        other.armed_ = false;
    }

    guard& operator=(guard&& other) noexcept {
        if (this != &other) {
            reset();
            slot_ = other.slot_;
            status_ = other.status_;
            armed_ = other.armed_;
            other.armed_ = false;
        }
        return *this;
    }

    void reset() noexcept {
        if (armed_) {
            detail::remove_slot(slot_);
            armed_ = false;
        }
    }

    uint32_t release() noexcept {
        armed_ = false;
        return slot_;
    }

    bool active() const noexcept { return armed_; }
    explicit operator bool() const noexcept { return armed_; }
    status error() const noexcept { return status_; }
    uint32_t slot() const noexcept { return slot_; }

private:
    uint32_t slot_ = detail::k_max_slots;
    status status_ = status::invalid_address;
    bool armed_ = false;
};

inline guard install(void* address, trigger cond, width w,
                     callback_fn cb, void* user_data = nullptr,
                     scope sc = scope::all_threads) noexcept {
    if (!address || !cb) {
        return guard(status::invalid_address);
    }

    if (cond == trigger::execute) {
        if (w != width::byte1) {
            return guard(status::invalid_width);
        }
    } else {
        uintptr_t align = static_cast<uintptr_t>(w);
        if ((reinterpret_cast<uintptr_t>(address) & (align - 1)) != 0) {
            return guard(status::unaligned_address);
        }
    }

    auto& st = detail::state::instance();
    std::lock_guard<std::mutex> lk(st.writer_mu);

    if (!detail::ensure_veh_locked(st)) {
        return guard(status::veh_failed);
    }

    uint32_t free_idx = detail::k_max_slots;
    for (uint32_t i = 0; i < detail::k_max_slots; ++i) {
        if (!st.slots[i].active.load(std::memory_order_relaxed)) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == detail::k_max_slots) {
        return guard(status::no_free_slot);
    }

    auto& s = st.slots[free_idx];
    s.address = reinterpret_cast<uintptr_t>(address);
    s.cond = cond;
    s.len = w;
    s.sc = sc;
    s.cb = cb;
    s.user_data = user_data;
    s.active.store(true, std::memory_order_release);

    status rc = detail::apply_slot(free_idx, true, s.address, cond, w, sc);
    if (rc != status::ok) {
        s.active.store(false, std::memory_order_release);
        s.address = 0;
        s.cb = nullptr;
        s.user_data = nullptr;
        return guard(rc);
    }

    return guard(free_idx, status::ok);
}

inline guard hook_exec(void* address, callback_fn cb, void* user_data = nullptr,
                       scope sc = scope::all_threads) noexcept {
    return install(address, trigger::execute, width::byte1, cb, user_data, sc);
}

inline guard watch_write(void* address, width w, callback_fn cb, void* user_data = nullptr,
                         scope sc = scope::all_threads) noexcept {
    return install(address, trigger::write, w, cb, user_data, sc);
}

inline guard watch_access(void* address, width w, callback_fn cb, void* user_data = nullptr,
                          scope sc = scope::all_threads) noexcept {
    return install(address, trigger::read_write, w, cb, user_data, sc);
}

inline status remove(uint32_t slot) noexcept {
    return detail::remove_slot(slot);
}

inline status sync_thread(HANDLE thread = GetCurrentThread()) noexcept {
    auto& st = detail::state::instance();
    std::lock_guard<std::mutex> lk(st.writer_mu);

    bool is_self = (thread == GetCurrentThread()) ||
                   (GetThreadId(thread) == GetCurrentThreadId());

    if (!is_self && SuspendThread(thread) == static_cast<DWORD>(-1)) {
        return status::context_failed;
    }

    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    bool ok = GetThreadContext(thread, &ctx) != FALSE;
    if (ok) {
        for (uint32_t i = 0; i < detail::k_max_slots; ++i) {
            const auto& s = st.slots[i];
            if (s.active.load(std::memory_order_relaxed) && s.sc == scope::all_threads) {
                detail::set_dr_reg(ctx, i, s.address);
                detail::set_dr7_slot(ctx.Dr7, i, s.cond, s.len);
            }
        }
        ok = SetThreadContext(thread, &ctx) != FALSE;
    }

    if (!is_self) {
        ResumeThread(thread);
    }

    return ok ? status::ok : status::context_failed;
}

inline void shutdown() noexcept {
    for (uint32_t i = 0; i < detail::k_max_slots; ++i) {
        detail::remove_slot(i);
    }

    auto& st = detail::state::instance();
    std::lock_guard<std::mutex> lk(st.writer_mu);
    if (st.veh_handle) {
        RemoveVectoredExceptionHandler(st.veh_handle);
        st.veh_handle = nullptr;
    }
}

} // namespace hwbp
