// Copyright (c) 2021 The orientnet Authors. All rights reserved.
// Use of this source code is governed by a MIT-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#ifndef UTIL_CONCURRENT_SPSC_QUEUE_H_
#define UTIL_CONCURRENT_SPSC_QUEUE_H_

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>

// cache line size on modern x86 processors (in bytes)
size_t const cache_line_size = 64;

// single-producer/single-consumer queue
template <typename T>
class SPSCQueue {
 public:
  SPSCQueue() {
    node* n = new node;
    head_ = first_ = tail_copy_ = n;
    tail_.store(n, std::memory_order_relaxed);
  }

  ~SPSCQueue() {
    node* n = first_;
    do {
      node* next = n->next_.load(std::memory_order_relaxed);
      delete n;
      n = next;
    } while (n);
  }

  void enqueue(T v) {
    // Own the detached node until its value has been assigned successfully.
    std::unique_ptr<node> pending(alloc_node());
    pending->next_.store(nullptr, std::memory_order_relaxed);
    pending->value_ = v;
    node* n = pending.release();
    // Publish the initialized node to the consumer.
    head_->next_.store(n, std::memory_order_release);
    head_ = n;
  }
  // returns 'false' if queue is empty
  bool dequeue(T& v) {
    // Only the consumer updates tail_.
    node* tail = tail_.load(std::memory_order_relaxed);
    node* next = tail->next_.load(std::memory_order_acquire);
    if (!next) {
      return false;
    }

    v = next->value_;
    // Make the old tail available for reuse after reading the node.
    tail_.store(next, std::memory_order_release);
    return true;
  }

 private:  // internal node structure
  struct node {
    std::atomic<node*> next_{nullptr};
    T value_;
  };
  // consumer part accessed mainly by consumer, infrequently be producer
  std::atomic<node*> tail_{nullptr};  // tail of the queue
  // delimiter between consumer part and producer part,so that they situated on
  // different cache lines
  char cache_line_pad_[cache_line_size];
  // producer part accessed only by producer
  node* head_;       // head of the queue
  node* first_;      // first cached node, or the cached consumer boundary
  node* tail_copy_;  // last observed tail, excluded from the node cache

  node* alloc_node() {
    // first tries to allocate node from internal node cache,
    // if attempt fails, allocates node via ::operator new()

    // Refresh the boundary only when the known reusable nodes are exhausted.
    if (first_ == tail_copy_) {
      tail_copy_ = tail_.load(std::memory_order_acquire);
    }
    if (first_ == tail_copy_) {
      return new node;
    }
    // Only nodes strictly before the acquired tail can be reused.
    node* n = first_;
    first_ = n->next_.load(std::memory_order_relaxed);
    return n;
  }

  SPSCQueue(SPSCQueue const&) = delete;
  SPSCQueue& operator=(SPSCQueue const&) = delete;
  SPSCQueue(SPSCQueue&&) = delete;
  SPSCQueue& operator=(SPSCQueue&&) = delete;
};

#endif  // UTIL_CONCURRENT_SPSC_QUEUE_H_
