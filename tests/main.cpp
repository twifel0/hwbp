#include <hwbp/hwbp.hpp>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

#if defined(_MSC_VER) || defined(__clang__)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

static volatile int g_sink = 0;

NOINLINE static int add_values(int a, int b) {
    g_sink = a + b;
    return a + b;
}

NOINLINE static int mul_values(int a, int b) {
    g_sink = a * b;
    return a * b;
}

static void test_exec_arg_mutation() {
    auto* fn_addr = reinterpret_cast<uint8_t*>(&add_values);
    uint8_t before[16]{};
    std::memcpy(before, fn_addr, sizeof(before));

    std::atomic<int> hits{0};
    auto bp = hwbp::hook_exec(
        reinterpret_cast<void*>(&add_values),
        [](PCONTEXT ctx, void* ud) {
            auto* count = static_cast<std::atomic<int>*>(ud);
            count->fetch_add(1, std::memory_order_relaxed);
            ctx->Rcx = 100;
            ctx->Rdx = 23;
        },
        &hits,
        hwbp::scope::current_thread);

    CHECK(bp.active());
    CHECK(bp.error() == hwbp::status::ok);

    int res = add_values(2, 3);
    CHECK(res == 123);
    CHECK(hits.load() == 1);

    // verify code bytes were not touched
    uint8_t after[16]{};
    std::memcpy(after, fn_addr, sizeof(after));
    CHECK(std::memcmp(before, after, sizeof(before)) == 0);

    // second call must also fire (RF only skips once)
    res = add_values(4, 5);
    CHECK(res == 123);
    CHECK(hits.load() == 2);

    bp.reset();
    res = add_values(4, 5);
    CHECK(res == 9);
    CHECK(hits.load() == 2);
}

static void test_write_and_access_watchpoints() {
    alignas(8) volatile uint64_t target = 0x1122334455667788ULL;
    struct watch_ctx {
        std::atomic<int> hits{0};
        uintptr_t last_rip = 0;
    } wctx;

    auto wp = hwbp::watch_write(
        const_cast<uint64_t*>(&target),
        hwbp::width::byte8,
        [](PCONTEXT ctx, void* ud) {
            auto* w = static_cast<watch_ctx*>(ud);
            w->last_rip = ctx->Rip;
            w->hits.fetch_add(1, std::memory_order_relaxed);
        },
        &wctx,
        hwbp::scope::current_thread);

    CHECK(wp.active());

    // reading should not trip a write-only watchpoint
    uint64_t r = target;
    CHECK(r == 0x1122334455667788ULL);
    CHECK(wctx.hits.load() == 0);

    target = 0xCAFEBABE00000001ULL;
    CHECK(wctx.hits.load() == 1);
    CHECK(wctx.last_rip != 0);

    wp.reset();
    target = 0x42;
    CHECK(wctx.hits.load() == 1);

    // read_write watchpoint should trip on loads as well
    alignas(4) volatile uint32_t rw_val = 77;
    std::atomic<int> rw_hits{0};
    auto rwp = hwbp::watch_access(
        const_cast<uint32_t*>(&rw_val),
        hwbp::width::byte4,
        [](PCONTEXT, void* ud) {
            static_cast<std::atomic<int>*>(ud)->fetch_add(1, std::memory_order_relaxed);
        },
        &rw_hits,
        hwbp::scope::current_thread);

    CHECK(rwp.active());
    uint32_t copy = rw_val;
    CHECK(copy == 77);
    CHECK(rw_hits.load() >= 1);
}

static void test_multithread_propagation() {
    std::atomic<bool> ready{false};
    std::atomic<bool> go{false};
    std::atomic<bool> done{false};
    std::atomic<int> worker_result{0};

    std::thread worker([&]() {
        ready.store(true, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            Sleep(1);
        }
        worker_result.store(mul_values(3, 4), std::memory_order_release);
        done.store(true, std::memory_order_release);
    });

    while (!ready.load(std::memory_order_acquire)) {
        Sleep(1);
    }

    std::atomic<int> hits{0};
    auto bp = hwbp::hook_exec(
        reinterpret_cast<void*>(&mul_values),
        [](PCONTEXT ctx, void* ud) {
            static_cast<std::atomic<int>*>(ud)->fetch_add(1, std::memory_order_relaxed);
            ctx->Rcx = 10;
            ctx->Rdx = 20;
        },
        &hits,
        hwbp::scope::all_threads);

    CHECK(bp.active());
    go.store(true, std::memory_order_release);
    worker.join();

    CHECK(done.load());
    CHECK(hits.load() == 1);
    CHECK(worker_result.load() == 200);
}

static void test_slot_limits_and_validation() {
    alignas(8) uint8_t buf[16]{};

    auto bad_align = hwbp::watch_write(buf + 1, hwbp::width::byte4,
        [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    CHECK(!bad_align.active());
    CHECK(bad_align.error() == hwbp::status::unaligned_address);

    auto bad_width = hwbp::install(buf, hwbp::trigger::execute, hwbp::width::byte4,
        [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    CHECK(!bad_width.active());
    CHECK(bad_width.error() == hwbp::status::invalid_width);

    auto g0 = hwbp::watch_write(buf + 0, hwbp::width::byte1, [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    auto g1 = hwbp::watch_write(buf + 1, hwbp::width::byte1, [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    auto g2 = hwbp::watch_write(buf + 2, hwbp::width::byte1, [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    auto g3 = hwbp::watch_write(buf + 3, hwbp::width::byte1, [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    CHECK(g0 && g1 && g2 && g3);

    auto g4 = hwbp::watch_write(buf + 4, hwbp::width::byte1, [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    CHECK(!g4);
    CHECK(g4.error() == hwbp::status::no_free_slot);

    g1.reset();
    auto g5 = hwbp::watch_write(buf + 4, hwbp::width::byte1, [](PCONTEXT, void*) {}, nullptr, hwbp::scope::current_thread);
    CHECK(g5.active());
    CHECK(g5.slot() == 1);
}

static void test_rip_detour_and_new_thread_sync() {
    auto bp = hwbp::hook_exec(
        reinterpret_cast<void*>(&add_values),
        [](PCONTEXT ctx, void*) {
            ctx->Rip = reinterpret_cast<DWORD64>(&mul_values);
        },
        nullptr,
        hwbp::scope::all_threads);

    CHECK(bp.active());
    CHECK(add_values(6, 7) == 42);

    // threads created after install won't inherit dr0-dr7 until synced
    std::atomic<int> before_sync{0};
    std::atomic<int> after_sync{0};
    std::thread late_worker([&]() {
        before_sync.store(add_values(6, 7), std::memory_order_release);
        hwbp::sync_thread();
        after_sync.store(add_values(6, 7), std::memory_order_release);
    });
    late_worker.join();

    CHECK(before_sync.load() == 13);
    CHECK(after_sync.load() == 42);
}

int main() {
    test_exec_arg_mutation();
    test_write_and_access_watchpoints();
    test_multithread_propagation();
    test_slot_limits_and_validation();
    test_rip_detour_and_new_thread_sync();

    hwbp::shutdown();

    if (g_failures == 0) {
        std::printf("all tests passed\n");
        return 0;
    }
    std::fprintf(stderr, "%d test(s) failed\n", g_failures);
    return 1;
}
