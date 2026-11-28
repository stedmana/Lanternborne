// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdlib>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <setjmp.h>
// Renderer tests have no guest process. Clock/host-thread services work; guest accesses abort.
extern "C" {
thread_local sigjmp_buf* runtime_fault_recover = nullptr;
uint32_t runtime_disabled_optimizations = 0;
uint64_t runtime_experiment_bits = 0;
uint64_t runtime_tsc_frequency() { return 1000000000; }
int runtime_file_translate(const char*, char*, size_t) { std::abort(); }
uint64_t runtime_memory_clamp(uintptr_t, uint64_t) { std::abort(); }
uint64_t runtime_process_time_us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
int runtime_memory_region(uintptr_t, uintptr_t*, uintptr_t*, int*) { std::abort(); }
void runtime_memory_set_gpu_hooks(void (*)(uintptr_t, uint64_t),
    void (*)(uintptr_t, uint64_t), void (*)(uintptr_t, uint64_t)) { std::abort(); }
void runtime_thread_attach_host(const char*) {}
void runtime_memory_gpu_protect(uintptr_t, uint64_t, int, int) { std::abort(); }
uint64_t runtime_protect_stats[6];
uint64_t runtime_excl_stats[8];
void runtime_restart() { std::abort(); }
uint64_t runtime_process_time_counter() { return runtime_process_time_us() * 1000; }
int32_t* runtime_errno() { std::abort(); }
int runtime_memory_write_backing(uintptr_t, const void*, uint64_t) { std::abort(); }
void runtime_memory_read_backing(uintptr_t, void*, uint64_t) { std::abort(); }
const uint64_t* runtime_memory_generation() { static const uint64_t generation = 0; return &generation; }
void runtime_memory_note_write(uintptr_t, uint64_t) { std::abort(); }
void runtime_memory_set_note_write_hook(void (*)(uintptr_t, uint64_t)) {}
void runtime_memory_set_cpu_write_hook(void (*)(uintptr_t, uint64_t)) {}
void runtime_memory_set_write_watch(uintptr_t, uint64_t, int) { std::abort(); }
void runtime_memory_set_guest_chunk_allocator(int (*)(uint64_t, uint64_t)) {}
void runtime_memory_set_guest_chunk_whole(int) {}
int runtime_memory_vma_info(uintptr_t, int*, int*, uintptr_t*) { std::abort(); }
void runtime_memory_trap(uintptr_t, uint64_t, unsigned, int) { std::abort(); }
unsigned runtime_memory_trap_reasons(uintptr_t) { std::abort(); }
int runtime_memory_direct_phys(uintptr_t, uint64_t*, uintptr_t*) { std::abort(); }
void* runtime_memory_backing_pointer(uint64_t) { std::abort(); }
uintptr_t runtime_memory_resolve(const char*) { std::abort(); }
void runtime_wait_report(double) {}
void runtime_sleep_stats(uint64_t* calls, uint64_t* ns) { *calls = 0; *ns = 0; }
uint64_t runtime_heap_growths() { return 0; }
// The UMA / texture-home / write-tracking part of the runtime (src/runtime_memory.c, runtime_thread.c, runtime_wait.c) that libbbgpu
// calls: these tests have no guest memory, so the ones that would touch it abort and the reports do nothing. libbbgpu is linked with
// --allow-shlib-undefined, so a missing one shows up on a phone as "cannot locate symbol ... referenced by libbbgpu.so" and
// run-device-tests.sh lists the undefined runtime_ symbols after the build: add new ones here.
#define STUB_ABORT(name) void name() { std::abort(); }
#define STUB_NOOP(name) void name() {}
STUB_NOOP(runtime_blocked_report)
STUB_NOOP(runtime_code_patch_note)
STUB_ABORT(runtime_low_map)
STUB_ABORT(runtime_memory_demote)
STUB_NOOP(runtime_memory_fault_repeats)
STUB_ABORT(runtime_memory_granule_scan)
STUB_ABORT(runtime_memory_granule_shared)
STUB_ABORT(runtime_memory_home)
STUB_ABORT(runtime_memory_home_alive)
STUB_ABORT(runtime_memory_home_granule)
STUB_ABORT(runtime_memory_home_restore)
STUB_ABORT(runtime_memory_home_ticket)
STUB_ABORT(runtime_memory_home_tickets)
STUB_ABORT(runtime_memory_home_touches)
STUB_ABORT(runtime_memory_home_unstale)
STUB_ABORT(runtime_memory_homed_pages)
STUB_ABORT(runtime_memory_is_mapped)
STUB_ABORT(runtime_memory_maps_count)
STUB_ABORT(runtime_memory_promote)
STUB_ABORT(runtime_memory_restore_access)
STUB_NOOP(runtime_memory_set_granule_allocator)
STUB_NOOP(runtime_memory_set_home_hook)
STUB_NOOP(runtime_memory_set_page_protected)
STUB_NOOP(runtime_memory_set_prepare_write_hook)
STUB_NOOP(runtime_memory_set_protect_trace)
STUB_NOOP(runtime_memory_uma_demote_stats)
STUB_NOOP(runtime_memory_uma_stats)
int runtime_restarting() { return 0; }
int runtime_thread_is_guest() { return 0; }
}
