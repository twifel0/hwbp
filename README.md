# hwbp

header-only x64 hardware breakpoint and data watchpoint library on top of windows VEH (`Dr0`-`Dr3` / `Dr7`).

lets you intercept function entries, mutate registers / redirect `Rip`, or catch memory reads and writes without modifying `.text` pages.

### usage

```cpp
#include <hwbp/hwbp.hpp>

auto bp = hwbp::hook_exec(
    reinterpret_cast<void*>(&target_fn),
    [](PCONTEXT ctx, void*) {
        ctx->Rdx = 0; // override 2nd arg
    });

auto wp = hwbp::watch_write(
    &state.health,
    hwbp::width::byte4,
    [](PCONTEXT ctx, void* ud) {
        // ctx->Rip points to the instruction after the store
    },
    &state);
```

`hwbp::guard` is move-only and clears the register slot across threads on destruction. pass `hwbp::scope::current_thread` if you don't want thread enumeration.

### example output

```text
[exec] rip=0x7ff61a6b1190 rcx=35 rdx=20 -> forcing rdx=0
damage=35
[write] rip=0x7ff61a6b11af health=65
final health=65
```

### notes

- x64 only; 4 concurrent breakpoints max (`Dr0`-`Dr3`).
- data watchpoints must be naturally aligned to `width` (2/4/8 bytes); `execute` requires `width::byte1`.
- execute callbacks resume the original instruction via `EFlags.RF` (bit 16) unless `ctx->Rip` is changed, in which case control jumps straight to the new address.
- the VEH dispatch path is lock-free (`in_flight` atomic counter per slot) so suspending other threads while updating debug contexts won't deadlock against an active handler.
- threads created *after* `install()` don't automatically inherit debug registers; call `hwbp::sync_thread()` from the new thread (or hook `LdrInitializeThunk` / `NtCreateThreadEx` externally).
- keep callbacks short and avoid allocations or locks that could contend with suspended threads.

### build

```bash
cmake -B build
cmake --build build --config Release
```

tested with msvc (`/W4`) and clang++ (`-Wall -Wextra`) on windows x64.

### license

mit
