// Copyright 2020 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "src/shared_queue.h"

#include <atomic>
#include <optional>
#include <thread>

#include "gtest/gtest.h"

#include "include/proxy-wasm/vm_id_handle.h"

namespace proxy_wasm {

namespace {

// A VM without an engine, which is all that registering a queue takes.
struct RegistrantWasm : public WasmBase {
  explicit RegistrantWasm(std::string_view vm_id) : WasmBase(nullptr, vm_id, "", "", {}, {}) {}
};

// Counts live allocations, so that a test can tell when an allocate_shared block is freed.
template <typename T> struct CountingAllocator {
  using value_type = T;
  explicit CountingAllocator(std::shared_ptr<size_t> live) : live(std::move(live)) {}
  template <typename U> CountingAllocator(const CountingAllocator<U> &other) : live(other.live) {}
  T *allocate(size_t count) {
    ++*live;
    return std::allocator<T>().allocate(count);
  }
  void deallocate(T *ptr, size_t count) {
    --*live;
    std::allocator<T>().deallocate(ptr, count);
  }
  template <typename U> bool operator==(const CountingAllocator<U> &other) const {
    return live == other.live;
  }
  template <typename U> bool operator!=(const CountingAllocator<U> &other) const {
    return live != other.live;
  }
  std::shared_ptr<size_t> live;
};

// Counts its calls in `*calls`. Destroying its last copy uses `shared_queue`, which deadlocks if
// the queue still holds its lock, and then increments `*released`.
CallOnThreadFunction makeReentrantCallback(SharedQueue *shared_queue, size_t *calls,
                                           size_t *released) {
  std::shared_ptr<void> on_release(nullptr, [shared_queue, released](void * /*unused*/) {
    shared_queue->resolveQueue("", "");
    shared_queue->releaseRegistrant(nullptr);
    ++*released;
  });
  return [calls, on_release](const std::function<void()> &f) {
    ++*calls;
    f();
  };
}

} // namespace

TEST(SharedQueue, NextQueueToken) {
  SharedQueue shared_queue(false);
  RegistrantWasm wasm("a");
  for (auto i = 1; i < 5; i++) {
    EXPECT_EQ(i, shared_queue.nextQueueToken());
  }
  EXPECT_EQ(5, shared_queue.registerQueue("a", "b", 1, nullptr, wasm));
}

TEST(SharedQueue, SingleThread) {
  SharedQueue shared_queue(false);
  std::string_view vm_id = "id";
  std::string_view queue_name = "name";
  uint32_t context_id = 1;
  RegistrantWasm silent_wasm(vm_id); // Registers without call_on_thread.
  RegistrantWasm wasm(vm_id);

  for (auto i = 0; i < 3; i++) {
    // same token
    EXPECT_EQ(1, shared_queue.registerQueue(vm_id, queue_name, context_id, nullptr, silent_wasm));
  }
  EXPECT_EQ(1, shared_queue.resolveQueue(vm_id, queue_name));
  EXPECT_EQ(0, shared_queue.resolveQueue(vm_id, "non-exist"));
  EXPECT_EQ(0, shared_queue.resolveQueue("non-exist", queue_name));

  auto called = 0;
  std::function<void(std::function<void()>)> call_on_thread =
      [&called, &shared_queue, vm_id](const std::function<void()> &f) {
        called++;
        // Deadlocks if the queue still holds its lock.
        EXPECT_EQ(2, shared_queue.resolveQueue(vm_id, "name2"));
        f(); // onQueueReady delivery is covered by the SharedQueue tests in wasm_test.cc.
      };
  queue_name = "name2";
  auto token = shared_queue.registerQueue(vm_id, queue_name, context_id, call_on_thread, wasm);
  EXPECT_EQ(2, token);

  std::string data;
  EXPECT_EQ(WasmResult::NotFound, shared_queue.dequeue(0, &data));
  EXPECT_EQ(WasmResult::Empty, shared_queue.dequeue(token, &data));

  std::string value = "value";
  EXPECT_EQ(WasmResult::NotFound, shared_queue.enqueue(0, value));
  EXPECT_EQ(WasmResult::Ok, shared_queue.enqueue(token, value));
  EXPECT_EQ(1, called);

  // A registrant without call_on_thread is notified neither of the backlog nor of new items.
  EXPECT_EQ(token, shared_queue.registerQueue(vm_id, queue_name, context_id, nullptr, silent_wasm));
  EXPECT_EQ(WasmResult::Ok, shared_queue.enqueue(token, "value2"));
  EXPECT_EQ(1, called);

  // One with call_on_thread is notified once per item it takes over, but not when it registers its
  // own queue again.
  EXPECT_EQ(token, shared_queue.registerQueue(vm_id, queue_name, context_id, call_on_thread, wasm));
  EXPECT_EQ(3, called);
  EXPECT_EQ(token, shared_queue.registerQueue(vm_id, queue_name, context_id, call_on_thread, wasm));
  EXPECT_EQ(3, called);

  EXPECT_EQ(WasmResult::Ok, shared_queue.dequeue(token, &data));
  EXPECT_EQ(data, "value");
  EXPECT_EQ(WasmResult::Ok, shared_queue.dequeue(token, &data));
  EXPECT_EQ(data, "value2");
}

void enqueueData(SharedQueue *shared_queue, uint32_t token, size_t num) {
  for (size_t i = 0; i < num; i++) {
    shared_queue->enqueue(token, "a");
  }
}

void dequeueData(SharedQueue *shared_queue, uint32_t token, size_t *dequeued_count) {
  std::string data;
  while (WasmResult::Ok == shared_queue->dequeue(token, &data)) {
    (*dequeued_count)++;
  }
}

TEST(SharedQueue, Concurrent) {
  SharedQueue shared_queue(false);
  std::string_view vm_id = "id";
  std::string_view queue_name = "name";
  uint32_t context_id = 1;
  RegistrantWasm wasm(vm_id);

  auto queued_count = 0;
  std::mutex mutex;
  std::function<void(std::function<void()>)> call_on_thread =
      [&mutex, &queued_count](const std::function<void()> &f) {
        std::lock_guard<std::mutex> lock(mutex);
        queued_count++;
        f(); // onQueueReady delivery is covered by the SharedQueue tests in wasm_test.cc.
      };
  auto token = shared_queue.registerQueue(vm_id, queue_name, context_id, call_on_thread, wasm);
  EXPECT_EQ(1, token);

  std::thread enqueue_first(enqueueData, &shared_queue, token, 100);
  std::thread enqueue_second(enqueueData, &shared_queue, token, 100);
  enqueue_first.join();
  enqueue_second.join();
  EXPECT_EQ(queued_count, 200);

  size_t first_cnt = 0;
  size_t second_cnt = 0;
  std::thread dequeue_first(dequeueData, &shared_queue, token, &first_cnt);
  std::thread dequeue_second(dequeueData, &shared_queue, token, &second_cnt);
  dequeue_first.join();
  dequeue_second.join();
  EXPECT_EQ(first_cnt + second_cnt, 200);
}

TEST(SharedQueue, DeleteByVmId) {
  SharedQueue shared_queue(false);
  const auto *vm_id_1 = "id_1";
  const auto *vm_id_2 = "id_2";
  uint32_t context_id = 1;
  auto queue_num_per_vm = 3;
  RegistrantWasm wasm(vm_id_1);

  for (auto i = 1; i < queue_num_per_vm; i++) {
    EXPECT_EQ(i, shared_queue.registerQueue(vm_id_1, std::to_string(i), context_id, nullptr, wasm));
    EXPECT_EQ(i, shared_queue.resolveQueue(vm_id_1, std::to_string(i)));
  }

  for (auto i = queue_num_per_vm; i < 2 * queue_num_per_vm; i++) {
    EXPECT_EQ(i, shared_queue.registerQueue(vm_id_2, std::to_string(i), context_id, nullptr, wasm));
    EXPECT_EQ(i, shared_queue.resolveQueue(vm_id_2, std::to_string(i)));
  }

  shared_queue.deleteByVmId(vm_id_1);
  for (auto i = 1; i < queue_num_per_vm; i++) {
    EXPECT_EQ(0, shared_queue.resolveQueue(vm_id_1, std::to_string(i)));
  }

  for (auto i = queue_num_per_vm; i < 2 * queue_num_per_vm; i++) {
    EXPECT_EQ(i, shared_queue.resolveQueue(vm_id_2, std::to_string(i)));
  }
}

TEST(SharedQueue, VmIdHandleCleanup) {
  // VmIdHandle callbacks cannot be unregistered, so a local SharedQueue would leave a dangling one.
  auto &shared_queue = getGlobalSharedQueue();
  std::string_view vm_id = "proxy_wasm_shared_queue_test";
  std::string_view queue_name = "name";
  RegistrantWasm wasm("other_vm_id"); // Holds no handle for `vm_id`.

  auto handle = getVmIdHandle(vm_id);
  auto token = shared_queue.registerQueue(vm_id, queue_name, 1, nullptr, wasm);
  EXPECT_NE(0, token);
  EXPECT_EQ(token, shared_queue.resolveQueue(vm_id, queue_name));

  handle.reset();
  EXPECT_EQ(0, shared_queue.resolveQueue(vm_id, queue_name));
}

// Releasing a registrant frees the VM's storage and destroys its callback at once, the latter
// outside the lock. Its queues keep their items, and other registrants keep their queues.
TEST(SharedQueue, ReleaseRegistrantDropsStorageAndCallbacksOutsideLock) {
  auto &shared_queue = getGlobalSharedQueue();
  const std::string_view vm_id = "release_registrant_test";
  const auto vm_id_handle = getVmIdHandle(vm_id); // Keeps the queues when their VM is destroyed.
  const auto live = std::make_shared<size_t>(0);
  size_t old_calls = 0;
  size_t new_calls = 0;
  size_t released = 0;

  // `old_wasm` registers three queues, then `new_wasm` takes one of them over.
  auto old_wasm =
      std::allocate_shared<RegistrantWasm>(CountingAllocator<RegistrantWasm>(live), vm_id);
  auto old_callback = makeReentrantCallback(&shared_queue, &old_calls, &released);
  const auto first = shared_queue.registerQueue(vm_id, "first", 1, old_callback, *old_wasm);
  const auto second = shared_queue.registerQueue(vm_id, "second", 1, old_callback, *old_wasm);
  const auto taken = shared_queue.registerQueue(vm_id, "taken", 1, old_callback, *old_wasm);
  old_callback = nullptr; // Leaves the registrant with the last copy.
  const auto new_callback = makeReentrantCallback(&shared_queue, &new_calls, &released);
  RegistrantWasm new_wasm(vm_id);
  EXPECT_EQ(taken, shared_queue.registerQueue(vm_id, "taken", 1, new_callback, new_wasm));
  EXPECT_EQ(WasmResult::Ok, shared_queue.enqueue(first, "queued"));
  EXPECT_EQ(WasmResult::Ok, shared_queue.enqueue(second, "queued"));
  EXPECT_EQ(2, old_calls);
  EXPECT_EQ(1, *live);

  old_wasm.reset();
  EXPECT_EQ(0, *live);
  EXPECT_EQ(1, released);

  std::string data;
  for (const auto token : {first, second}) {
    EXPECT_EQ(WasmResult::Ok, shared_queue.enqueue(token, "later"));
    EXPECT_EQ(WasmResult::Ok, shared_queue.dequeue(token, &data));
    EXPECT_EQ(data, "queued");
  }
  EXPECT_EQ(2, old_calls);
  EXPECT_EQ(WasmResult::Ok, shared_queue.enqueue(taken, "item"));
  EXPECT_EQ(1, new_calls);

  // VMs that come and go at one address are separate registrants, even in a queue that ~WasmBase()
  // does not release them from. There, each one displaces the entry its predecessor left behind.
  SharedQueue local_queue(false);
  std::vector<size_t> calls(3);
  released = 0;
  std::optional<RegistrantWasm> slot;
  std::shared_ptr<WasmBase> wasm;
  for (size_t i = 0; i < calls.size(); i++) {
    wasm.reset(); // Empties `slot` before the next VM is built in it.
    wasm.reset(&slot.emplace(vm_id), [&slot](WasmBase * /*wasm*/) { slot.reset(); });
    const auto callback = makeReentrantCallback(&local_queue, &calls[i], &released);
    const auto token = local_queue.registerQueue(vm_id, "name", 1, callback, *wasm);
    EXPECT_EQ(i, released);
    EXPECT_EQ(WasmResult::Ok, local_queue.enqueue(token, "item"));
    EXPECT_EQ(i + 1, calls[i]); // One for each item found at takeover and one for the new item.
  }
  local_queue.releaseRegistrant(wasm.get());
  EXPECT_EQ(calls.size(), released);
}

// VMs take a queue over from one another and are destroyed while other threads use it. No item is
// lost that way. Deleting the queue in between drops items, but must be just as safe.
TEST(SharedQueue, ConcurrentLifecycle) {
  auto &shared_queue = getGlobalSharedQueue();
  const std::string_view vm_id = "concurrent_lifecycle_test";
  const auto vm_id_handle = getVmIdHandle(vm_id); // Leaves deletion to the calls below.
  const auto resolve = [&]() { return shared_queue.resolveQueue(vm_id, "name"); };
  const auto register_new_wasm = [&](std::atomic<size_t> *notified) {
    auto wasm = std::make_shared<RegistrantWasm>(vm_id);
    const CallOnThreadFunction call_on_thread = [notified](const std::function<void()> &f) {
      ++*notified;
      f();
    };
    shared_queue.registerQueue(vm_id, "name", 1, call_on_thread, *wasm);
    return wasm;
  };

  for (const bool delete_queue : {false, true}) {
    std::atomic<size_t> seed_notified{0};
    std::atomic<size_t> notified{0};
    std::atomic<size_t> enqueued{0};
    std::atomic<size_t> dequeued{0};
    std::atomic<bool> stop{false};
    auto wasm = register_new_wasm(&seed_notified);
    std::thread producer([&]() {
      while (!stop) {
        // A takeover posts the whole backlog, so bound it unless deletion does.
        if ((delete_queue || enqueued < dequeued + 1000) &&
            shared_queue.enqueue(resolve(), "a") == WasmResult::Ok) {
          ++enqueued;
        }
      }
    });
    std::thread consumer([&]() {
      std::string data;
      while (!stop) {
        if (shared_queue.dequeue(resolve(), &data) == WasmResult::Ok) {
          ++dequeued;
        }
      }
    });

    // Replace the VM only once both threads are at work, and until they have moved many more items,
    // so that the replacements are known to overlap with their calls.
    while (seed_notified == 0 || dequeued == 0) {
      std::this_thread::yield();
    }
    const size_t target = enqueued + 10000;
    while (enqueued < target) {
      if (delete_queue) {
        shared_queue.deleteByVmId(vm_id);
      }
      wasm = register_new_wasm(&notified);
    }
    stop = true;
    producer.join();
    consumer.join();

    size_t left = 0;
    dequeueData(&shared_queue, resolve(), &left);
    EXPECT_GT(enqueued.load(), 0U);
    EXPECT_GT(notified.load(), 0U); // Counts only the VMs that replaced the first one.
    if (!delete_queue) {
      EXPECT_EQ(enqueued.load(), dequeued.load() + left);
    }
  }

  shared_queue.deleteByVmId(vm_id);
  EXPECT_EQ(0, resolve());
}

} // namespace proxy_wasm
