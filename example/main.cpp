#include <hwbp/hwbp.hpp>

#include <cstdint>
#include <cstdio>

#if defined(_MSC_VER) || defined(__clang__)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif

struct player_state {
    uint32_t id;
    uint32_t health;
};

NOINLINE static int compute_damage(int base, int armor) {
    int out = base - armor;
    return out > 0 ? out : 0;
}

NOINLINE static void apply_hit(player_state* p, uint32_t dmg) {
    p->health = (p->health > dmg) ? (p->health - dmg) : 0;
}

int main() {
    player_state ps{1, 100};

    // 1) intercept compute_damage and clamp armor argument (rdx) to 0
    auto exec_bp = hwbp::hook_exec(
        reinterpret_cast<void*>(&compute_damage),
        [](PCONTEXT ctx, void*) {
            std::printf("[exec] rip=0x%llx rcx=%lld rdx=%lld -> forcing rdx=0\n",
                        ctx->Rip,
                        static_cast<long long>(ctx->Rcx),
                        static_cast<long long>(ctx->Rdx));
            ctx->Rdx = 0;
        });

    // 2) watch writes to ps.health without patching apply_hit
    auto data_bp = hwbp::watch_write(
        &ps.health,
        hwbp::width::byte4,
        [](PCONTEXT ctx, void* ud) {
            auto* st = static_cast<player_state*>(ud);
            std::printf("[write] rip=0x%llx health=%u\n", ctx->Rip, st->health);
        },
        &ps);

    if (!exec_bp || !data_bp) {
        std::fprintf(stderr, "failed to arm breakpoints\n");
        return 1;
    }

    int dmg = compute_damage(35, 20);
    std::printf("damage=%d\n", dmg);
    apply_hit(&ps, static_cast<uint32_t>(dmg));
    std::printf("final health=%u\n", ps.health);

    exec_bp.reset();
    data_bp.reset();
    hwbp::shutdown();
    return 0;
}
