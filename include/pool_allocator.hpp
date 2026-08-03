#pragma once

#include <cassert>
#include <cstddef>
#include <memory>
#include <new>

namespace lob {

// A fixed-capacity pool allocator with a free list.
//
// WHY THIS EXISTS
// ---------------
// Calling `new` for every order is expensive for reasons that have nothing to
// do with the order itself:
//
//   1. malloc has to pick a size class, walk internal bins, and possibly split
//      or coalesce blocks. That is branchy, unpredictable work.
//   2. malloc is thread-safe, so it takes a lock (or at minimum touches a
//      per-thread cache with atomics). We pay for that even single-threaded.
//   3. If the heap runs dry it calls into the kernel (mmap/brk). That is a
//      syscall in the middle of your hot path.
//   4. malloc hands back addresses scattered across the heap, so consecutive
//      orders land on unrelated cache lines and every access is a cache miss.
//
// The pool fixes all four: it grabs one big block up front, and afterwards
// allocation is "take the front of a linked list" and deallocation is "put it
// back on the front". No locks, no size classes, no syscalls, and every order
// lives inside one contiguous region so the hardware prefetcher can help us.
//
// The cost is that capacity is fixed at construction. That is exactly the
// trade a trading system wants: you size the pool for your worst case at
// startup and then you never touch the allocator again.
template <typename T>
class PoolAllocator {
public:
    explicit PoolAllocator(std::size_t capacity)
        : slots_(new Slot[capacity]), capacity_(capacity) {
        assert(capacity > 0);

        // Thread every slot onto the free list, front to back, once.
        // After this loop the pool never allocates memory again.
        for (std::size_t i = 0; i + 1 < capacity_; ++i) {
            slots_[i].next_free = &slots_[i + 1];
        }
        slots_[capacity_ - 1].next_free = nullptr;
        free_head_ = &slots_[0];
    }

    // Non-copyable: two pools sharing one block of storage would double-free.
    PoolAllocator(const PoolAllocator&)            = delete;
    PoolAllocator& operator=(const PoolAllocator&) = delete;

    // POP. Take the slot at the head of the free list and unlink it.
    // Returns nullptr if the pool is exhausted.
    //
    // This is the whole "allocation" in v2: one null check, one pointer load,
    // one pointer store. Compare that to a malloc call.
    T* allocate() {
        if (free_head_ == nullptr) {
            return nullptr; // pool exhausted; caller decides what to do
        }
        Slot* slot = free_head_;         // remember the head
        free_head_ = slot->next_free;    // head advances to the next free slot
        ++in_use_;
        return reinterpret_cast<T*>(slot); // all union members share one address
    }

    // PUSH. Return a slot to the free list by making it the new head.
    //
    // Note we push onto the *front*, not the back. That is deliberate: the slot
    // we just freed is the one most likely to still be sitting in L1 cache, so
    // handing it straight back out on the next allocate() is the cache-friendly
    // choice. A queue (push back / pop front) would hand out the coldest slot
    // every time.
    void deallocate(T* object) {
        if (object == nullptr) {
            return;
        }
        Slot* slot = reinterpret_cast<Slot*>(object);
        slot->next_free = free_head_;    // dead slot points at the old head
        free_head_ = slot;               // and becomes the new head
        --in_use_;
    }

    // Convenience wrappers that pair the raw slot handling above with T's
    // lifetime. These are what the order book actually calls.
    T* construct(const T& value) {
        T* memory = allocate();
        if (memory == nullptr) {
            return nullptr;
        }
        // Placement new. This is NOT an allocation -- the parentheses argument
        // is an address we already own, and all it does is build a T there.
        // For a plain struct like Order it compiles down to the field stores
        // and nothing else: no malloc, no lock, no syscall.
        return new (memory) T(value);
    }

    void destroy(T* object) {
        if (object == nullptr) {
            return;
        }
        object->~T();        // run the destructor by hand (a no-op for Order)...
        deallocate(object);  // ...then push the raw slot back onto the free list
    }

    std::size_t in_use() const { return in_use_; }
    std::size_t capacity() const { return capacity_; }

private:
    // The trick that makes the free list cost zero extra memory.
    //
    // A slot is only ever in one of two states: holding a live T, or sitting on
    // the free list. Those states never overlap in time, so we let them share
    // the same bytes. While the slot is free we use its storage to hold the
    // "next free slot" pointer. That is why there is no separate array of
    // indices or pointers anywhere in this class.
    union Slot {
        T     object;
        Slot* next_free;

        // A union containing a non-trivial type needs these written out by
        // hand. We manage T's lifetime ourselves (see construct/destroy below),
        // so both are deliberately empty of any T work.
        Slot() : next_free(nullptr) {}
        ~Slot() {}
    };

    std::unique_ptr<Slot[]> slots_;      // the one and only allocation
    Slot*                   free_head_ = nullptr;
    std::size_t             capacity_  = 0;
    std::size_t             in_use_    = 0;
};

} // namespace lob
