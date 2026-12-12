#include "arena_allocator.h"

#include <string.h>
#include "seika/assert.h"

// Header size rounded up to 8-byte alignment so the data pointer is always
// at least 8-byte aligned regardless of platform pointer width.
#define SKA_ARENA_CR_HEADER_SIZE ((sizeof(usize) + 7u) & ~7u)

// Align pointer forward to given alignment
static inline usize align_forward(usize ptr, usize alignment) {
    usize modulo = ptr & (alignment - 1);
    if (modulo != 0) {
        ptr += alignment - modulo;
    }
    return ptr;
}

SkaArena* ska_arena_init(usize capacity) {
    SKA_ASSERT(capacity > 0);

    SkaArena* arena = SKA_ALLOC(SkaArena);
    arena->buffer = ska_mem_global_allocate(capacity);
    arena->capacity = capacity;
    arena->offset = 0;
    arena->owns_buffer = true;

    return arena;
}

SkaArena* ska_arena_init_from_buffer(void* buffer, usize size) {
    SKA_ASSERT(buffer);
    SKA_ASSERT(size > 0);

    SkaArena* arena = SKA_ALLOC(SkaArena);
    arena->buffer = buffer;
    arena->capacity = size;
    arena->offset = 0;
    arena->owns_buffer = false;

    return arena;
}

void ska_arena_deinit(SkaArena* arena) {
    if (!arena) return;

    if (arena->owns_buffer && arena->buffer) {
        SKA_FREE(arena->buffer);
    }

    SKA_FREE(arena);
}

void ska_arena_reset(SkaArena* arena) {
    SKA_ASSERT(arena);
    arena->offset = 0;
}

usize ska_arena_get_used(const SkaArena* arena) {
    SKA_ASSERT(arena);
    return arena->offset;
}

usize ska_arena_get_remaining(const SkaArena* arena) {
    SKA_ASSERT(arena);
    return arena->capacity - arena->offset;
}

void* ska_arena_get_current_ptr(const SkaArena* arena) {
    SKA_ASSERT(arena);
    return (void*)((usize)arena->buffer + arena->offset);
}

void* ska_arena_alloc(SkaArena* arena, usize size) {
    SKA_ASSERT(arena);
    SKA_ASSERT(arena->buffer);

    if (size == 0) return NULL;

    // Default 8-byte alignment
    usize current_ptr = (usize)arena->buffer + arena->offset;
    usize aligned_ptr = align_forward(current_ptr, 8);
    usize alignment_offset = aligned_ptr - current_ptr;

    // Check space
    if (arena->offset + alignment_offset + size > arena->capacity) {
        SKA_ASSERT_REL_FMT(false,
            "Arena out of memory! Requested: %zu bytes, Available: %zu bytes",
            size, arena->capacity - arena->offset);
        return NULL;
    }

    void* ptr = (void*)aligned_ptr;
    arena->offset += alignment_offset + size;

    return ptr;
}

void* ska_arena_alloc_zeroed(SkaArena* arena, usize size) {
    void* ptr = ska_arena_alloc(arena, size);
    if (ptr) {
        memset(ptr, 0, size);
    }
    return ptr;
}

// TODO: Figure out when to add alignment param for allocator interface
void* ska_arena_alloc_aligned(SkaArena* arena, usize size, usize alignment) {
    SKA_ASSERT(arena);
    SKA_ASSERT(arena->buffer);
    SKA_ASSERT((alignment & (alignment - 1)) == 0); // Must be power of 2

    if (size == 0) return NULL;

    usize current_ptr = (usize)arena->buffer + arena->offset;
    usize aligned_ptr = align_forward(current_ptr, alignment);
    usize alignment_offset = aligned_ptr - current_ptr;

    if (arena->offset + alignment_offset + size > arena->capacity) {
        SKA_ASSERT_REL_FMT(false,
            "Arena out of memory! Requested: %zu bytes (aligned to %zu), Available: %zu bytes",
            size, alignment, arena->capacity - arena->offset);
        return NULL;
    }

    void* ptr = (void*)aligned_ptr;
    arena->offset += alignment_offset + size;

    return ptr;
}

// Allocator interface

SkaAllocator ska_mem_arena_allocator_init(usize block_size) {
    SkaArena* arena = ska_arena_init(block_size);

    SkaAllocator allocator = {
        .context = arena,
        .allocate = ska_mem_arena_allocator_allocate,
        .allocate_zeroed = ska_mem_arena_allocator_allocate_zeroed,
        .reallocate = ska_mem_arena_allocator_reallocate,
        .free = ska_mem_arena_allocator_free
    };

    return allocator;
}
void ska_mem_arena_allocator_deinit(SkaAllocator allocator) {
    SkaArena* arena = (SkaArena*)allocator.context;
    ska_arena_deinit(arena);
}

void* ska_mem_arena_allocator_allocate(SkaAllocator* allocator, usize bytes) {
    SkaArena* arena = (SkaArena*)allocator->context;
    return ska_arena_alloc(arena, bytes);
}

void* ska_mem_arena_allocator_allocate_zeroed(SkaAllocator* allocator, usize bytes) {
    SkaArena* arena = (SkaArena*)allocator->context;
    return ska_arena_alloc_zeroed(arena, bytes);
}

void* ska_mem_arena_allocator_reallocate(SkaAllocator* allocator, void* memory, usize bytes) {
    // TODO: Determine if we want to do something else...
    SKA_ASSERT_FMT(false, "Arena allocator does not support reallocation");
    return NULL;
}

// No-op
void ska_mem_arena_allocator_free(SkaAllocator* allocator, void* memory) {}

// ============================================================================
// Copy-realloc arena allocator implementation
// ============================================================================
// A chain of blocks: when the current one is full a new one is added (at least
// block_size, bigger for a bigger request), so it never runs out and nothing
// already handed out moves.

typedef struct SkaArenaCrBlock {
    struct SkaArenaCrBlock* prev; // the block filled before this one, NULL for the first
    usize capacity;               // bytes of data after the (aligned) block header
    usize offset;                 // bytes of data used
} SkaArenaCrBlock;

typedef struct SkaArenaCr {
    SkaArenaCrBlock* current; // the block allocations come from
    usize block_size;         // the data capacity of a new block, unless a request needs more
    usize used;               // bytes used in every block, headers and padding included
    usize reserved;           // bytes of data capacity in every block
} SkaArenaCr;

#define SKA_ARENA_CR_BLOCK_HEADER_SIZE ((sizeof(SkaArenaCrBlock) + 15u) & ~(usize)15u)

static inline char* ska_arena_cr_block_data(SkaArenaCrBlock* block) {
    return (char*)block + SKA_ARENA_CR_BLOCK_HEADER_SIZE;
}

static SkaArenaCrBlock* ska_arena_cr_new_block(SkaArenaCr* cr, usize at_least) {
    const usize capacity = at_least > cr->block_size ? at_least : cr->block_size;
    SkaArenaCrBlock* block = (SkaArenaCrBlock*)ska_mem_global_allocate(SKA_ARENA_CR_BLOCK_HEADER_SIZE + capacity);
    SKA_ASSERT_REL_FMT(block != NULL, "Arena out of memory! Could not add a block of %zu bytes", capacity);
    block->prev = cr->current;
    block->capacity = capacity;
    block->offset = 0;
    cr->current = block;
    cr->reserved += capacity;
    return block;
}

static void* ska_arena_cr_allocate(SkaAllocator* allocator, usize bytes) {
    SkaArenaCr* cr = (SkaArenaCr*)allocator->context;
    const usize size = (SKA_ARENA_CR_HEADER_SIZE + bytes + 7u) & ~(usize)7u;
    SkaArenaCrBlock* block = cr->current;
    if (block->capacity - block->offset < size) {
        block = ska_arena_cr_new_block(cr, size);
    }
    char* raw = ska_arena_cr_block_data(block) + block->offset;
    block->offset += size;
    cr->used += size;
    *(usize*)raw = bytes;
    return raw + SKA_ARENA_CR_HEADER_SIZE;
}

static void* ska_arena_cr_allocate_zeroed(SkaAllocator* allocator, usize bytes) {
    void* ptr = ska_arena_cr_allocate(allocator, bytes);
    if (ptr) { memset(ptr, 0, bytes); }
    return ptr;
}

static void* ska_arena_cr_reallocate(SkaAllocator* allocator, void* memory, usize bytes) {
    if (!memory) { return ska_arena_cr_allocate(allocator, bytes); }
    SkaArenaCr* cr = (SkaArenaCr*)allocator->context;
    char* raw = (char*)memory - SKA_ARENA_CR_HEADER_SIZE;
    const usize old_size = *(usize*)raw;
    // The last allocation in the current block grows or shrinks where it is.
    SkaArenaCrBlock* block = cr->current;
    char* end = ska_arena_cr_block_data(block) + block->offset;
    const usize old_span = (SKA_ARENA_CR_HEADER_SIZE + old_size + 7u) & ~(usize)7u;
    if (raw + old_span == end) {
        const usize new_span = (SKA_ARENA_CR_HEADER_SIZE + bytes + 7u) & ~(usize)7u;
        const usize start = block->offset - old_span;
        if (block->capacity - start >= new_span) {
            block->offset = start + new_span;
            cr->used = cr->used - old_span + new_span;
            *(usize*)raw = bytes;
            return memory;
        }
    }
    void* new_ptr = ska_arena_cr_allocate(allocator, bytes);
    memcpy(new_ptr, memory, old_size < bytes ? old_size : bytes);
    // Old block is abandoned in the arena -- reclaimed on next reset.
    return new_ptr;
}

static void ska_arena_cr_free(SkaAllocator* allocator, void* memory) {
    (void)allocator; (void)memory; // no-op; arena reset frees everything
}

SkaAllocator ska_mem_arena_copy_realloc_init(usize block_size) {
    SKA_ASSERT(block_size > 0);
    SkaArenaCr* cr = SKA_ALLOC_ZEROED(SkaArenaCr);
    cr->block_size = block_size;
    ska_arena_cr_new_block(cr, block_size);
    return (SkaAllocator){
        .context         = cr,
        .allocate        = ska_arena_cr_allocate,
        .allocate_zeroed = ska_arena_cr_allocate_zeroed,
        .reallocate      = ska_arena_cr_reallocate,
        .free            = ska_arena_cr_free,
    };
}

void ska_mem_arena_copy_realloc_deinit(SkaAllocator allocator) {
    SkaArenaCr* cr = (SkaArenaCr*)allocator.context;
    if (!cr) return;
    SkaArenaCrBlock* block = cr->current;
    while (block) {
        SkaArenaCrBlock* prev = block->prev;
        SKA_FREE(block);
        block = prev;
    }
    SKA_FREE(cr);
}

void ska_mem_arena_copy_realloc_reset(SkaAllocator* allocator) {
    // Keeps the first block and frees the rest.
    SkaArenaCr* cr = (SkaArenaCr*)allocator->context;
    SkaArenaCrBlock* block = cr->current;
    while (block->prev) {
        SkaArenaCrBlock* prev = block->prev;
        SKA_FREE(block);
        block = prev;
    }
    block->offset = 0;
    cr->current = block;
    cr->used = 0;
    cr->reserved = block->capacity;
}

usize ska_mem_arena_copy_realloc_get_used(SkaAllocator allocator) {
    return ((const SkaArenaCr*)allocator.context)->used;
}

usize ska_mem_arena_copy_realloc_get_reserved(SkaAllocator allocator) {
    return ((const SkaArenaCr*)allocator.context)->reserved;
}
