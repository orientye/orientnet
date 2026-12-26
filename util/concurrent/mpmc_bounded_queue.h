// Copyright (c) 2021 The orientnet Authors. All rights reserved.
// Use of this source code is governed by a MIT-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#ifndef UTIL_CONCURRENT_MPMC_BOUNDED_QUEUE_H_
#define UTIL_CONCURRENT_MPMC_BOUNDED_QUEUE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "util/align.h"

template <typename T>
struct MPMCBoundedQueue {
  explicit MPMCBoundedQueue(std::uint32_t capacity)
      : capacity_(capacity),
        mask_(static_cast<std::size_t>(capacity) - 1),
        buffer_(new cell[capacity]),
        enqueue_pos_(0),
        dequeue_pos_(0) {
    if (capacity < 2 || (capacity & (capacity - 1)) != 0) {
      delete[] buffer_;
      throw std::invalid_argument("MPMC capacity must be a power of two >= 2");
    }

    for (std::size_t i = 0; i < capacity_; ++i) {
      buffer_[i].sequence.store(i, std::memory_order_relaxed);
    }
  }

  ~MPMCBoundedQueue() {
    // Destruction must happen after all producers and consumers have stopped.
    auto pos = dequeue_pos_.load(std::memory_order_relaxed);
    auto const end = enqueue_pos_.load(std::memory_order_relaxed);
    while (pos != end) {
      buffer_[pos & mask_].value()->~T();
      ++pos;
    }
    delete[] buffer_;
  }

  MPMCBoundedQueue(const MPMCBoundedQueue&) = delete;
  MPMCBoundedQueue& operator=(const MPMCBoundedQueue&) = delete;
  MPMCBoundedQueue(MPMCBoundedQueue&&) = delete;
  MPMCBoundedQueue& operator=(MPMCBoundedQueue&&) = delete;

  // T is copied before a slot is reserved. Its move construction must not
  // throw after the producer has claimed a slot.
  bool enqueue(T value) {
    static_assert(std::is_nothrow_move_constructible<T>::value,
                  "MPMCBoundedQueue requires a noexcept move constructor");

    auto pos = enqueue_pos_.load(std::memory_order_relaxed);
    for (;;) {
      cell& slot = buffer_[pos & mask_];
      auto const sequence = slot.sequence.load(std::memory_order_acquire);
      auto const difference =
          static_cast<std::intptr_t>(sequence) -
          static_cast<std::intptr_t>(pos);

      if (difference == 0) {
        if (enqueue_pos_.compare_exchange_weak(
                pos, pos + 1, std::memory_order_relaxed,
                std::memory_order_relaxed)) {
          new (slot.value()) T(std::move(value));
          slot.sequence.store(pos + 1, std::memory_order_release);
          return true;
        }
      } else if (difference < 0) {
        return false;
      } else {
        pos = enqueue_pos_.load(std::memory_order_relaxed);
      }
    }
  }

  bool dequeue(T& value) {
    static_assert(std::is_nothrow_move_assignable<T>::value,
                  "MPMCBoundedQueue requires a noexcept move assignment");

    auto pos = dequeue_pos_.load(std::memory_order_relaxed);
    for (;;) {
      cell& slot = buffer_[pos & mask_];
      auto const sequence = slot.sequence.load(std::memory_order_acquire);
      auto const difference =
          static_cast<std::intptr_t>(sequence) -
          static_cast<std::intptr_t>(pos + 1);

      if (difference == 0) {
        if (dequeue_pos_.compare_exchange_weak(
                pos, pos + 1, std::memory_order_relaxed,
                std::memory_order_relaxed)) {
          T* const stored_value = slot.value();
          value = std::move(*stored_value);
          stored_value->~T();
          slot.sequence.store(pos + capacity_, std::memory_order_release);
          return true;
        }
      } else if (difference < 0) {
        return false;
      } else {
        pos = dequeue_pos_.load(std::memory_order_relaxed);
      }
    }
  }

  bool empty() const {
    return dequeue_pos_.load(std::memory_order_relaxed) ==
           enqueue_pos_.load(std::memory_order_relaxed);
  }

  bool full() const {
    auto const enqueue = enqueue_pos_.load(std::memory_order_relaxed);
    auto const dequeue = dequeue_pos_.load(std::memory_order_relaxed);
    return enqueue - dequeue >= capacity_;
  }

  std::uint32_t capacity() const { return capacity_; }

 private:
  struct cell {
    cell() : sequence(0) {}

    T* value() {
      return reinterpret_cast<T*>(&storage);
    }

    std::atomic<std::size_t> sequence;
    typename std::aligned_storage<sizeof(T), alignof(T)>::type storage;
  };

  std::uint32_t const capacity_;
  std::size_t const mask_;
  cell* const buffer_;
  alignas(hardware_destructive_interference_size)
      std::atomic<std::size_t> enqueue_pos_;
  alignas(hardware_destructive_interference_size)
      std::atomic<std::size_t> dequeue_pos_;
};

#endif  // UTIL_CONCURRENT_MPMC_BOUNDED_QUEUE_H_
