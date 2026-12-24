// Copyright (c) 2021 The orientnet Authors. All rights reserved.
// Use of this source code is governed by a MIT-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include "util/concurrent/spsc_queue.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "test/3rdparty/doctest/doctest.h"
#include "test/benchmark.h"

namespace SQT {

template <typename T>
struct TestDataGenerator {
  T limit() const { return 1 << 24; }
  T generate() const { return rand() % 80; }
};

template <>
struct TestDataGenerator<std::string> {
  unsigned int limit() const { return 1 << 24; }
  std::string generate() const { return std::string(12, ' '); }
};

template <class TestType, std::uint32_t capacity>
void test() {
  std::unique_ptr<TestType> const t(new TestType(capacity));
  (*t)();
}

template <typename T>
class CorrectTest {
 public:
  explicit CorrectTest(std::uint32_t capacity)
      : queue_(), produce_finish_(false) {
    const size_t sz = test_data_generator_.limit();
    test_data_.reserve(sz);
    for (size_t i = 0; i < sz; ++i) {
      test_data_.push_back(test_data_generator_.generate());
    }
  }

  void operator()() {
    std::thread producer([this] { this->produce(); });
    std::thread consumer([this] { this->consume(); });
    producer.join();
    produce_finish_ = true;
    consumer.join();
  }

  void produce() {
    for (auto& data : test_data_) {
      queue_.enqueue(data);
    }
  }

  void consume() {
    for (auto expect : test_data_) {
    again:
      T data;
      if (!queue_.dequeue(data)) {
        if (produce_finish_) {
          if (!queue_.dequeue(data)) {
            FAIL("produce_finish_ too early");
            return;
          }
        } else {
          goto again;
        }
      }
      CHECK(data == expect);
    }
  }

 private:
  SPSCQueue<T> queue_;
  std::vector<T> test_data_;
  TestDataGenerator<T> test_data_generator_;
  std::atomic<bool> produce_finish_;
};

struct ThrowingValue {
  explicit ThrowingValue(int value = 0, bool fail_assignment = false)
      : value(value), fail_assignment(fail_assignment) {
    ++live;
  }

  ThrowingValue(const ThrowingValue& other)
      : value(other.value), fail_assignment(other.fail_assignment) {
    ++live;
  }

  ThrowingValue& operator=(const ThrowingValue& other) {
    if (other.fail_assignment) {
      throw std::runtime_error("copy assignment failed");
    }
    value = other.value;
    fail_assignment = other.fail_assignment;
    return *this;
  }

  ~ThrowingValue() { --live; }

  static int live;
  int value;
  bool fail_assignment;
};

int ThrowingValue::live = 0;

struct ReuseValue {
  // Each new node default-constructs its payload. Enqueue inputs and the
  // consumer's output use the other constructor.
  ReuseValue() { default_constructions.fetch_add(1, std::memory_order_relaxed); }
  explicit ReuseValue(std::size_t sequence) : sequence(sequence) {}

  static std::atomic<std::size_t> default_constructions;
  std::size_t sequence = 0;
};

std::atomic<std::size_t> ReuseValue::default_constructions{0};

}  // namespace SQT

//////////////////////////////////////////////////////////////////////
TEST_CASE("SPSCQueue correct") {
  Benchmark bm;
  SQT::test<SQT::CorrectTest<int>, 2>();
  SQT::test<SQT::CorrectTest<int>, 0xff>();
  SQT::test<SQT::CorrectTest<int>, 0xffff>();
  SQT::test<SQT::CorrectTest<int>, 0xffffff>();
  SQT::test<SQT::CorrectTest<double>, 2>();
  SQT::test<SQT::CorrectTest<double>, 0xff>();
  SQT::test<SQT::CorrectTest<double>, 0xffff>();
  SQT::test<SQT::CorrectTest<double>, 0xffffff>();
  SQT::test<SQT::CorrectTest<std::string>, 2>();
  SQT::test<SQT::CorrectTest<std::string>, 0xff>();
  SQT::test<SQT::CorrectTest<std::string>, 0xffff>();
  SQT::test<SQT::CorrectTest<std::string>, 0xffffff>();
  bm.count("SPSCQueue correct");
}

TEST_CASE("SPSCQueue perf") {}

TEST_CASE("SPSCQueue destructor") {}

TEST_CASE("SPSCQueue empty and full") {}

TEST_CASE("SPSCQueue reuses nodes under concurrent FIFO traffic") {
  using SQT::ReuseValue;
  constexpr std::size_t message_count = 100000;
  constexpr std::size_t windows[] = {1, 4};

  for (const std::size_t window : windows) {
    ReuseValue::default_constructions.store(0, std::memory_order_relaxed);
    SPSCQueue<ReuseValue> queue;
    ReuseValue output(message_count);
    std::atomic<std::size_t> consumed{0};
    std::atomic<bool> stop{false};
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(30);

    std::thread producer([&] {
      for (std::size_t sequence = 0; sequence < message_count; ++sequence) {
        // Limit the backlog without synchronizing the queue's payload access.
        while (sequence >= window &&
               consumed.load(std::memory_order_relaxed) <= sequence - window) {
          if (stop.load(std::memory_order_relaxed)) {
            return;
          }
          std::this_thread::yield();
        }
        queue.enqueue(ReuseValue(sequence));
      }
    });

    std::size_t received = 0;
    bool timed_out = false;
    while (received < message_count) {
      if (!queue.dequeue(output)) {
        if (std::chrono::steady_clock::now() >= deadline) {
          timed_out = true;
          break;
        }
        std::this_thread::yield();
        continue;
      }
      if (output.sequence != received) {
        break;
      }
      ++received;
      consumed.store(received, std::memory_order_relaxed);
    }

    stop.store(true, std::memory_order_relaxed);
    producer.join();

    CAPTURE(window);
    CAPTURE(received);
    CAPTURE(output.sequence);
    REQUIRE_FALSE(timed_out);
    REQUIRE(received == message_count);
    CHECK_FALSE(queue.dequeue(output));

    const auto node_count =
        ReuseValue::default_constructions.load(std::memory_order_relaxed);
    CHECK(node_count >= 2);
    // Allow extra allocations when the producer observes a stale tail.
    CHECK(node_count < message_count / 10);
  }
}

TEST_CASE("SPSCQueue enqueue exception safety") {
  using SQT::ThrowingValue;
  const int initial_live = ThrowingValue::live;
  {
    SPSCQueue<ThrowingValue> queue;
    ThrowingValue input(42);
    ThrowingValue output;
    ThrowingValue failing(0, true);
    auto check_failed_enqueue = [&] {
      bool threw = false;
      try {
        queue.enqueue(failing);
      } catch (const std::runtime_error&) {
        threw = true;
      }
      CHECK(threw);
      CHECK_FALSE(queue.dequeue(output));
    };

    // The first failing enqueue allocates a new node.
    check_failed_enqueue();

    queue.enqueue(input);
    REQUIRE(queue.dequeue(output));
    CHECK(output.value == 42);

    // Consuming the value made the old dummy node available for reuse.
    check_failed_enqueue();

    queue.enqueue(input);
    REQUIRE(queue.dequeue(output));
    CHECK(output.value == 42);
  }
  CHECK(ThrowingValue::live == initial_live);
}
