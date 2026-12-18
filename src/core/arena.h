// SPDX-License-Identifier: GPL-3.0-or-later
//
// A reusable monotonic (bump) arena for per-tick scratch storage.
//
// The arena owns a linked list of fixed-capacity blocks and hands out
// sequentially aligned slices from the current block. It never calls
// destructors: use it for trivially destructible scratch data, or destroy
// non-trivial objects yourself before resetting. `reset()` keeps and reuses the
// first block and frees every block grown after it, so a steady-state tick pays
// no allocator calls once its high-water mark is reached.
//
// Alignment is supported up to any power-of-two value; `max_align_t` is the
// default for byte allocations and blocks are allocated with aligned `operator
// new`, so standard-aligned types need no extra bookkeeping.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <type_traits>

namespace mc::core {

class Arena {
public:
  // A rollback point from `mark()`. Blocks allocated after the mark are freed
  // by `reset(mark)`; bytes allocated before it stay live.
  struct Mark {
    void* block = nullptr;
    std::size_t used = 0;
    std::size_t allocated_bytes = 0;
    std::size_t allocation_count = 0;
  };

  explicit Arena(std::size_t block_size = 64u * 1024u) noexcept
      : block_size_(block_size != 0 ? block_size : 64u * 1024u) {}

  ~Arena() {
    release();
  }

  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;
  Arena(Arena&&) = delete;
  Arena& operator=(Arena&&) = delete;

  // Allocate `bytes` of storage aligned to `alignment` (a power of two).
  // Throws std::bad_alloc when the request is too large or cannot be backed.
  // Zero-byte requests return a non-null aligned pointer without consuming
  // space; a zero-byte request with an invalid alignment still throws.
  [[nodiscard]] void* allocate_bytes(std::size_t bytes,
                                     std::size_t alignment = alignof(std::max_align_t)) {
    void* p = try_allocate_bytes(bytes, alignment);
    if (p == nullptr)
      throw std::bad_alloc();
    return p;
  }

  // Non-throwing form: returns nullptr for invalid alignment, overflow, or an
  // allocation failure (including a failed block allocation).
  [[nodiscard]] void*
  try_allocate_bytes(std::size_t bytes,
                     std::size_t alignment = alignof(std::max_align_t)) noexcept {
    if (alignment == 0 || !std::has_single_bit(alignment))
      return nullptr;
    if (bytes > std::numeric_limits<std::size_t>::max() - alignment)
      return nullptr;
    // `round_up(bytes, 64)` and the address arithmetic below must not wrap.
    if (bytes > std::numeric_limits<std::size_t>::max() - 64)
      return nullptr;
    if (alignment > std::numeric_limits<std::size_t>::max() / 2 ||
        sizeof(Block) > std::numeric_limits<std::size_t>::max() - (alignment - 1))
      return nullptr;
    const std::size_t needed = bytes != 0 ? bytes : 1;
    if (needed > std::numeric_limits<std::size_t>::max() - sizeof(Block) - alignment)
      return nullptr;

    Block* block = current_;
    // A block whose alignment is smaller than the request cannot satisfy it
    // even if there is room, so grow a suitably aligned block.
    if (block != nullptr && block->alignment >= alignment) {
      std::byte* base = payload(block);
      const std::uintptr_t begin = reinterpret_cast<std::uintptr_t>(base);
      if (block->used <= block->capacity) {
        const std::uintptr_t cursor = begin + block->used;
        if (cursor <= std::numeric_limits<std::uintptr_t>::max() - (alignment - 1)) {
          const std::uintptr_t aligned = align_up(cursor, alignment);
          const std::size_t offset = static_cast<std::size_t>(aligned - begin);
          if (offset <= block->capacity && bytes <= block->capacity - offset) {
            if (bytes != 0)
              block->used = offset + bytes;
            ++allocations_;
            allocated_ += bytes;
            return reinterpret_cast<void*>(aligned);
          }
        }
      }
    }

    const std::size_t capacity = bytes > block_size_ ? round_up(bytes, 64u) : block_size_;
    const std::size_t block_alignment =
        alignment > alignof(std::max_align_t) ? alignment : alignof(std::max_align_t);
    Block* grown = allocate_block(capacity, block_alignment);
    if (grown == nullptr)
      return nullptr;
    if (tail_ != nullptr) {
      tail_->next = grown;
    } else {
      head_ = grown;
    }
    tail_ = grown;
    // Fresh block: payload is already aligned to block_alignment >= alignment.
    // A zero-byte request still gets a non-null pointer and consumes nothing.
    if (bytes != 0)
      grown->used = bytes;
    current_ = grown;
    ++allocations_;
    allocated_ += bytes;
    return payload(grown);
  }

  template <typename T> [[nodiscard]] T* allocate(std::size_t count = 1) {
    static_assert(std::is_trivially_destructible_v<T>,
                  "Arena does not run destructors; use trivially destructible scratch types");
    if (count != 0 && sizeof(T) > std::numeric_limits<std::size_t>::max() / count)
      throw std::bad_alloc();
    return static_cast<T*>(allocate_bytes(count * sizeof(T), alignof(T)));
  }

  template <typename T> [[nodiscard]] T* try_allocate(std::size_t count = 1) noexcept {
    static_assert(std::is_trivially_destructible_v<T>,
                  "Arena does not run destructors; use trivially destructible scratch types");
    if (count != 0 && sizeof(T) > std::numeric_limits<std::size_t>::max() / count)
      return nullptr;
    return static_cast<T*>(try_allocate_bytes(count * sizeof(T), alignof(T)));
  }

  // Rollback point: blocks and bytes handed out after this mark can be
  // reclaimed with reset(mark). Keeping the mark beyond the next reset(mark)
  // or reset() is invalid.
  [[nodiscard]] Mark mark() const noexcept {
    return Mark{current_, current_ != nullptr ? current_->used : 0, allocated_, allocations_};
  }

  // Roll back to a mark. Blocks allocated after the mark's block are freed.
  // A mark from an empty arena resets the arena. An unknown mark is ignored.
  void reset(Mark mark) noexcept {
    if (mark.block == nullptr) {
      reset();
      return;
    }
    Block* target = nullptr;
    for (Block* block = head_; block != nullptr; block = block->next) {
      if (block == mark.block) {
        target = block;
        break;
      }
    }
    if (target == nullptr || mark.used > target->capacity)
      return;
    free_after(target);
    target->used = mark.used;
    current_ = target;
    allocated_ = mark.allocated_bytes;
    allocations_ = mark.allocation_count;
  }

  // Keep the first block (zeroed for reuse) and free every block grown after
  // it. Stats return to zero. The arena remains usable.
  void reset() noexcept {
    if (head_ == nullptr) {
      allocated_ = 0;
      allocations_ = 0;
      return;
    }
    free_after(head_);
    head_->used = 0;
    tail_ = head_;
    current_ = head_;
    allocated_ = 0;
    allocations_ = 0;
  }

  // Free every block, including the first. The arena remains usable and the
  // next allocation starts with a fresh first block.
  void release() noexcept {
    Block* block = head_;
    while (block != nullptr) {
      Block* next = block->next;
      free_block(block);
      block = next;
    }
    head_ = nullptr;
    tail_ = nullptr;
    current_ = nullptr;
    allocated_ = 0;
    allocations_ = 0;
  }

  [[nodiscard]] std::size_t bytes_allocated() const noexcept {
    return allocated_;
  }
  [[nodiscard]] std::size_t allocation_count() const noexcept {
    return allocations_;
  }
  [[nodiscard]] std::size_t blocks() const noexcept {
    std::size_t count = 0;
    for (const Block* block = head_; block != nullptr; block = block->next)
      ++count;
    return count;
  }
  [[nodiscard]] std::size_t capacity() const noexcept {
    std::size_t total = 0;
    for (const Block* block = head_; block != nullptr; block = block->next)
      total += block->capacity;
    return total;
  }
  [[nodiscard]] std::size_t block_size() const noexcept {
    return block_size_;
  }

private:
  struct Block {
    Block* next = nullptr;
    std::size_t capacity = 0;
    std::size_t used = 0;
    std::size_t alignment = alignof(std::max_align_t);
  };

  static constexpr std::uintptr_t align_up(std::uintptr_t value, std::size_t alignment) noexcept {
    return (value + (alignment - 1)) & ~(static_cast<std::uintptr_t>(alignment) - 1);
  }

  static constexpr std::size_t round_up(std::size_t value, std::size_t alignment) noexcept {
    return (value + (alignment - 1)) / alignment * alignment;
  }

  static std::byte* payload(Block* block) noexcept {
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(block + 1);
    return reinterpret_cast<std::byte*>(align_up(base, block->alignment));
  }

  static Block* allocate_block(std::size_t capacity, std::size_t alignment) noexcept {
    // The raw allocation is aligned to `alignment`; the payload starts after
    // the block header plus the padding needed to reach that alignment.
    if (sizeof(Block) > std::numeric_limits<std::uintptr_t>::max() - (alignment - 1))
      return nullptr;
    const std::uintptr_t payload_offset = align_up(sizeof(Block), alignment);
    if (capacity > std::numeric_limits<std::size_t>::max() - payload_offset)
      return nullptr;
    const std::size_t total = static_cast<std::size_t>(payload_offset) + capacity;
    void* raw = nullptr;
    try {
      raw = ::operator new(total, std::align_val_t{alignment});
    } catch (...) {
      raw = nullptr;
    }
    if (raw == nullptr)
      return nullptr;
    Block* block = ::new (raw) Block;
    block->next = nullptr;
    block->capacity = capacity;
    block->used = 0;
    block->alignment = alignment;
    return block;
  }

  static void free_block(Block* block) noexcept {
    if (block == nullptr)
      return;
    const std::size_t alignment = block->alignment;
    block->~Block();
    ::operator delete(block, std::align_val_t{alignment});
  }

  void free_after(Block* keep) noexcept {
    Block* block = keep != nullptr ? keep->next : nullptr;
    if (keep != nullptr)
      keep->next = nullptr;
    while (block != nullptr) {
      Block* next = block->next;
      free_block(block);
      block = next;
    }
    if (keep != nullptr)
      tail_ = keep;
  }

  Block* head_ = nullptr;
  Block* tail_ = nullptr;
  Block* current_ = nullptr;
  std::size_t block_size_ = 64u * 1024u;
  std::size_t allocated_ = 0;
  std::size_t allocations_ = 0;
};

// RAII rollback to the mark taken at construction. Dismiss it to keep the
// allocations (for example when returning a value that owns them).
class ArenaScope {
public:
  explicit ArenaScope(Arena& arena) noexcept : arena_(&arena), mark_(arena.mark()) {}
  ~ArenaScope() {
    if (arena_ != nullptr)
      arena_->reset(mark_);
  }
  ArenaScope(const ArenaScope&) = delete;
  ArenaScope& operator=(const ArenaScope&) = delete;

  void dismiss() noexcept {
    arena_ = nullptr;
  }

private:
  Arena* arena_;
  Arena::Mark mark_;
};

} // namespace mc::core
