#include "vgpu_protocol_bridge.h"
#include <stdatomic.h>

uint64_t vgpu_atomic_load_u64_acquire(const volatile uint64_t *ptr) {
    return atomic_load_explicit((const _Atomic uint64_t *)ptr, memory_order_acquire);
}

void vgpu_atomic_store_u64_release(volatile uint64_t *ptr, uint64_t val) {
    atomic_store_explicit((_Atomic uint64_t *)ptr, val, memory_order_release);
}

uint32_t vgpu_atomic_load_u32_acquire(const volatile uint32_t *ptr) {
    return atomic_load_explicit((const _Atomic uint32_t *)ptr, memory_order_acquire);
}

void vgpu_atomic_store_u32_release(volatile uint32_t *ptr, uint32_t val) {
    atomic_store_explicit((_Atomic uint32_t *)ptr, val, memory_order_release);
}

void vgpu_memory_barrier_acquire(void) {
    atomic_thread_fence(memory_order_acquire);
}

void vgpu_memory_barrier_release(void) {
    atomic_thread_fence(memory_order_release);
}
