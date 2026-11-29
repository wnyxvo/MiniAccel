#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "core/bounded_queue.hpp"
#include "test.hpp"
using namespace miniaccel;
using namespace miniaccel::internal;
static void testCapacityMatrix(size_t capacity, int producers_count,
                               int items_per_producer) {
  BoundedQueue<int> q(capacity);
  const int total = producers_count * items_per_producer;
  std::vector<std::atomic<int>> seen(static_cast<size_t>(total));
  for (auto& x : seen) x = 0;
  std::vector<std::thread> consumers, producers;
  for (int i = 0; i < 4; ++i)
    consumers.emplace_back([&] {
      for (;;) {
        auto x = q.pop();
        if (!x.ok()) break;
        ++seen[static_cast<size_t>(x.value())];
      }
    });
  for (int p = 0; p < producers_count; ++p)
    producers.emplace_back([&, p] {
      for (int j = 0; j < items_per_producer; ++j) {
        while (true) {
          auto s = q.push(p * items_per_producer + j);
          if (s.ok()) break;
          CHECK(s.code == StatusCode::QueueFull);
          std::this_thread::yield();
        }
        CHECK(q.size() <= capacity);
      }
    });
  for (auto& t : producers) t.join();
  q.close();
  for (auto& t : consumers) t.join();
  for (auto& x : seen) CHECK(x == 1);
  CHECK(q.push(1).code == StatusCode::Closed);
  CHECK(q.pop().status().code == StatusCode::Closed);
}
static void testCloseWakesBlockedConsumers() {
  BoundedQueue<int> q(8);
  std::atomic<int> entered{0}, woke_closed{0};
  std::vector<std::thread> consumers;
  for (int i = 0; i < 4; ++i)
    consumers.emplace_back([&] {
      entered.fetch_add(1);
      auto r = q.pop();
      if (!r.ok() && r.status().code == StatusCode::Closed)
        woke_closed.fetch_add(1);
    });
  while (entered.load() < 4) std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  q.close();
  for (auto& t : consumers) t.join();
  CHECK(woke_closed.load() == 4);
}
int main() {
  for (int round = 0; round < 10; ++round) testCapacityMatrix(8, 4, 100);
  // Week 1 Day 6 matrix: capacity = 1 / 8 / 64 with 4 producers x 2500 tasks.
  for (size_t cap : {size_t{1}, size_t{8}, size_t{64}})
    testCapacityMatrix(cap, 4, 2500);
  testCloseWakesBlockedConsumers();
  BoundedQueue<int> q(1);
  CHECK(q.push(1).ok());
  CHECK(q.push(2).code == StatusCode::QueueFull);
  q.close();
  CHECK(q.pop().value() == 1);
  CHECK(!q.pop().ok());
}
