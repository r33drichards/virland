#ifndef VGPU_PROTOCOL_BRIDGE_H
#define VGPU_PROTOCOL_BRIDGE_H

#include <stdint.h>
#include "../../../../common/protocol.h"

/*
 * Explicit C11 acquire/release atomic helpers for shared-memory ring indices
 * (guarantees ARM64 ldar / stlr instructions across the VM boundary).
 */
uint64_t vgpu_atomic_load_u64_acquire(const volatile uint64_t *ptr);
void     vgpu_atomic_store_u64_release(volatile uint64_t *ptr, uint64_t val);
uint32_t vgpu_atomic_load_u32_acquire(const volatile uint32_t *ptr);
void     vgpu_atomic_store_u32_release(volatile uint32_t *ptr, uint32_t val);
void     vgpu_memory_barrier_acquire(void);
void     vgpu_memory_barrier_release(void);

#endif /* VGPU_PROTOCOL_BRIDGE_H */
