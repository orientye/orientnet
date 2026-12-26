// Copyright (c) 2021 The orientnet Authors. All rights reserved.
// Use of this source code is governed by a MIT-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "util/concurrent/mpmc_bounded_queue.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test/3rdparty/doctest/doctest.h"

namespace {

struct Message {
  Message() = default;
  explicit Message(std::uint64_t id)
      : id(id), checksum(~id), text("mpmc-message-" + std::to_string(id)) {}

  Message(Message&&) noexcept = default;
  Message& operator=(Message&&) noexcept = default;
  Message(const Message&) = default;
  Message& operator=(const Message&) = default;

  std::uint64_t id = 0;
  std::uint64_t checksum = 0;
  std::string text;
};

void run_mpmc_fifo_test(std::uint32_t capacity, std::size_t producer_count,
                        std::size_t consumer_count,
                        std::size_t messages_per_producer) {
  MPMCBoundedQueue<Message> queue(capacity);
  const std::size_t total_messages = producer_count * messages_per_producer;
  std::unique_ptr<std::atomic<std::uint32_t>[]> seen(
      new std::atomic<std::uint32_t>[total_messages]);
  for (std::size_t i = 0; i < total_messages; ++i) {
    seen[i].store(0, std::memory_order_relaxed);
  }

  std::atomic<std::size_t> consumed(0);
  std::atomic<std::size_t> producers_done(0);
  std::atomic<bool> failed(false);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(30);

  std::vector<std::thread> producers;
  producers.reserve(producer_count);
  for (std::size_t producer = 0; producer < producer_count; ++producer) {
    producers.emplace_back([&, producer] {
      for (std::size_t sequence = 0; sequence < messages_per_producer;
           ++sequence) {
        const auto id = producer * messages_per_producer + sequence;
        for (;;) {
          if (queue.enqueue(Message(id))) {
            break;
          }
          if (std::chrono::steady_clock::now() >= deadline) {
            failed.store(true, std::memory_order_relaxed);
            return;
          }
          std::this_thread::yield();
        }
      }
      producers_done.fetch_add(1, std::memory_order_release);
    });
  }

  std::vector<std::thread> consumers;
  consumers.reserve(consumer_count);
  for (std::size_t consumer = 0; consumer < consumer_count; ++consumer) {
    consumers.emplace_back([&] {
      Message message;
      for (;;) {
        if (consumed.load(std::memory_order_relaxed) >= total_messages &&
            producers_done.load(std::memory_order_acquire) == producer_count) {
          return;
        }

        if (queue.dequeue(message)) {
          if (message.id >= total_messages ||
              message.checksum != ~message.id ||
              message.text != "mpmc-message-" + std::to_string(message.id)) {
            failed.store(true, std::memory_order_relaxed);
            return;
          }
          seen[message.id].fetch_add(1, std::memory_order_relaxed);
          consumed.fetch_add(1, std::memory_order_relaxed);
        } else if (std::chrono::steady_clock::now() >= deadline) {
          failed.store(true, std::memory_order_relaxed);
          return;
        } else {
          std::this_thread::yield();
        }
      }
    });
  }

  for (auto& producer : producers) {
    producer.join();
  }
  for (auto& consumer : consumers) {
    consumer.join();
  }

  REQUIRE_FALSE(failed.load(std::memory_order_relaxed));
  REQUIRE(consumed.load(std::memory_order_relaxed) == total_messages);
  for (std::size_t i = 0; i < total_messages; ++i) {
    CHECK(seen[i].load(std::memory_order_relaxed) == 1);
  }
  CHECK(queue.empty());
}

}  // namespace

TEST_CASE("MPMCBoundedQueue validates capacity") {
  auto rejects_capacity = [](std::uint32_t capacity) {
    bool threw = false;
    try {
      MPMCBoundedQueue<int> queue(capacity);
    } catch (const std::invalid_argument&) {
      threw = true;
    }
    return threw;
  };

  CHECK(rejects_capacity(3));
  CHECK(rejects_capacity(1));

  MPMCBoundedQueue<int> queue(2);
  CHECK(queue.capacity() == 2);
  CHECK(queue.empty());
  CHECK(queue.enqueue(1));
  CHECK(queue.enqueue(2));
  CHECK(queue.full());
  CHECK_FALSE(queue.enqueue(3));

  int value = 0;
  CHECK(queue.dequeue(value));
  CHECK(value == 1);
  CHECK(queue.dequeue(value));
  CHECK(value == 2);
  CHECK(queue.empty());
  CHECK_FALSE(queue.dequeue(value));
}

TEST_CASE("MPMCBoundedQueue multiple producers and consumers") {
  run_mpmc_fifo_test(2, 4, 4, 2000);
  run_mpmc_fifo_test(64, 4, 4, 10000);
}
