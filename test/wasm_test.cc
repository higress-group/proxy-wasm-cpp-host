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

#include "include/proxy-wasm/wasm.h"

#include <condition_variable>
#include <thread>
#include <unordered_set>

#include "gtest/gtest.h"

#include "include/proxy-wasm/exports.h"
#if defined(PROXY_WASM_HOST_ENGINE_NULL)
#include "include/proxy-wasm/null.h"
#include "include/proxy-wasm/null_plugin.h"
#endif

#include "test/utility.h"

#include "src/wasm.h"

namespace proxy_wasm {

INSTANTIATE_TEST_SUITE_P(WasmEngines, TestVm, testing::ValuesIn(getWasmEngines()),
                         [](const testing::TestParamInfo<std::string> &info) {
                           return info.param;
                         });

namespace {

enum class CloneResult {
  Normal,
  ReturnNull,
  NullWasm,
  Uninitializable,
  InitializeFailure,
  InitializeFailureWithoutState,
  InitializeRuntimeError,
};

struct ControlledFailureState {
  bool fail_start = false;
  bool fail_configure = false;
  bool trap_start = false;
  bool trap_configure = false;
  CloneResult clone_result = CloneResult::Normal;
  size_t starts = 0;
  size_t configures = 0;
  size_t shutdowns = 0;
};

class FailingLinkVm : public WasmVm {
public:
  explicit FailingLinkVm(FailState fail_state) : fail_state_(fail_state) {}

  std::string_view getEngineName() override { return "failing-link"; }
  Cloneable cloneable() override { return Cloneable::NotCloneable; }
  std::unique_ptr<WasmVm> clone() override { return nullptr; }
  bool load(std::string_view /*bytecode*/, std::string_view /*precompiled*/,
            const std::unordered_map<uint32_t, std::string> & /*function_names*/) override {
    return true;
  }
  bool link(std::string_view /*debug_name*/) override {
    if (fail_state_ != FailState::Ok) {
      fail(fail_state_, "injected link failure");
    }
    return false;
  }
  uint64_t getMemorySize() override { return 0; }
  std::optional<std::string_view> getMemory(uint64_t /*pointer*/, uint64_t /*size*/) override {
    return std::nullopt;
  }
  bool setMemory(uint64_t /*pointer*/, uint64_t /*size*/, const void * /*data*/) override {
    return false;
  }
  bool setWord(uint64_t /*pointer*/, Word /*data*/) override { return false; }
  bool getWord(uint64_t /*pointer*/, Word * /*data*/) override { return false; }
  size_t getWordSize() override { return sizeof(uint64_t); }
  std::string_view getPrecompiledSectionName() override { return {}; }

#define _GET_FUNCTION(_T)                                                                          \
  void getFunction(std::string_view /*function_name*/, _T *f) override { *f = nullptr; }
  FOR_ALL_WASM_VM_EXPORTS(_GET_FUNCTION)
#undef _GET_FUNCTION

#define _REGISTER_CALLBACK(_T)                                                                     \
  void registerCallback(std::string_view /*module_name*/, std::string_view /*function_name*/, _T,  \
                        typename ConvertFunctionTypeWordToUint32<_T>::type) override {}
  FOR_ALL_WASM_VM_IMPORTS(_REGISTER_CALLBACK)
#undef _REGISTER_CALLBACK

  void terminate() override {}
  bool usesWasmByteOrder() override { return false; }

private:
  FailState fail_state_;
};

class ControlledContext : public TestContext {
public:
  ControlledContext(WasmBase *wasm, const std::shared_ptr<PluginBase> &plugin,
                    std::shared_ptr<ControlledFailureState> state)
      : TestContext(wasm, plugin), state_(std::move(state)) {}

  // Count start calls while preserving the real guest callback unless failure is injected.
  bool onStart(std::shared_ptr<PluginBase> plugin) override {
    ++state_->starts;
    if (state_->trap_start) {
      wasm()->wasm_vm()->fail(FailState::RuntimeError, "injected start trap");
      return false;
    }
    return !state_->fail_start && TestContext::onStart(std::move(plugin));
  }

  // Count configure calls; injected traps retain the VM's actual runtime failure category.
  bool onConfigure(std::shared_ptr<PluginBase> plugin) override {
    ++state_->configures;
    if (state_->trap_configure) {
      wasm()->wasm_vm()->fail(FailState::RuntimeError, "injected configure trap");
      return false;
    }
    return !state_->fail_configure && TestContext::onConfigure(std::move(plugin));
  }

  // Observe actual root shutdown to detect duplicate handles that prematurely shut down a root.
  bool onDone() override {
    ++state_->shutdowns;
    return TestContext::onDone();
  }

private:
  std::shared_ptr<ControlledFailureState> state_;
};

class ControlledWasm : public TestWasm {
public:
  ControlledWasm(std::unique_ptr<WasmVm> wasm_vm, std::string_view vm_id,
                 std::string_view vm_configuration, std::string_view vm_key,
                 std::shared_ptr<ControlledFailureState> state)
      : TestWasm(std::move(wasm_vm), {}, vm_id, vm_configuration, vm_key),
        state_(std::move(state)) {}

  ControlledWasm(const std::shared_ptr<WasmHandleBase> &base_wasm_handle,
                 const WasmVmFactory &factory, std::shared_ptr<ControlledFailureState> state)
      : TestWasm(base_wasm_handle, factory), state_(std::move(state)) {}

  ContextBase *createRootContext(const std::shared_ptr<PluginBase> &plugin) override {
    return new ControlledContext(this, plugin, state_);
  }

private:
  std::shared_ptr<ControlledFailureState> state_;
};

class ErrorRecordingWasm : public WasmBase {
public:
  using WasmBase::WasmBase;

  void error(std::string_view message) override { last_error = message; }

  std::string last_error;
};

WasmHandleFactory makeControlledWasmFactory(const std::function<std::unique_ptr<WasmVm>()> &new_vm,
                                            const std::shared_ptr<ControlledFailureState> &state,
                                            std::string_view vm_id,
                                            std::string_view vm_configuration) {
  return [new_vm, state, vm_id = std::string(vm_id),
          vm_configuration = std::string(vm_configuration)](
             std::string_view vm_key) -> std::shared_ptr<WasmHandleBase> {
    auto wasm = std::make_shared<ControlledWasm>(new_vm(), vm_id, vm_configuration, vm_key, state);
    return std::make_shared<WasmHandleBase>(std::move(wasm));
  };
}

WasmHandleCloneFactory
makeControlledCloneFactory(const std::function<std::unique_ptr<WasmVm>()> &new_vm,
                           const std::shared_ptr<ControlledFailureState> &state,
                           std::shared_ptr<WasmHandleBase> *last_clone = nullptr) {
  return [new_vm, state, last_clone](const std::shared_ptr<WasmHandleBase> &base_wasm_handle)
             -> std::shared_ptr<WasmHandleBase> {
    if (state->clone_result == CloneResult::ReturnNull) {
      return nullptr;
    }

    std::shared_ptr<WasmBase> wasm;
    if (state->clone_result == CloneResult::NullWasm) {
      wasm = nullptr;
    } else if (state->clone_result == CloneResult::Uninitializable) {
      wasm = std::make_shared<WasmBase>(
          std::unique_ptr<WasmVm>{}, base_wasm_handle->wasm()->vm_id(),
          base_wasm_handle->wasm()->vm_configuration(), base_wasm_handle->wasm()->vm_key(),
          std::unordered_map<std::string, std::string>{}, AllowedCapabilitiesMap{});
    } else if (state->clone_result == CloneResult::InitializeFailureWithoutState ||
               state->clone_result == CloneResult::InitializeRuntimeError) {
      const auto fail_state = state->clone_result == CloneResult::InitializeRuntimeError
                                  ? FailState::RuntimeError
                                  : FailState::Ok;
      auto failing_vm = std::make_unique<FailingLinkVm>(fail_state);
      failing_vm->integration() = std::make_unique<TestIntegration>();
      wasm = std::make_shared<ControlledWasm>(
          std::move(failing_vm), base_wasm_handle->wasm()->vm_id(),
          base_wasm_handle->wasm()->vm_configuration(), base_wasm_handle->wasm()->vm_key(), state);
    } else {
      wasm = std::make_shared<ControlledWasm>(base_wasm_handle, new_vm, state);
      if (state->clone_result == CloneResult::InitializeFailure) {
        wasm->fail(FailState::UnableToInitializeCode, "injected initialize failure");
      }
    }
    auto handle = std::make_shared<WasmHandleBase>(std::move(wasm));
    if (last_clone) {
      *last_clone = handle;
    }
    return handle;
  };
}

PluginHandleFactory makePluginHandleFactory() {
  return [](const std::shared_ptr<WasmHandleBase> &wasm_handle,
            const std::shared_ptr<PluginBase> &plugin) {
    return std::make_shared<PluginHandleBase>(wasm_handle, plugin);
  };
}

class ObservedCanaryHandle : public WasmHandleBase {
public:
  using WasmHandleBase::WasmHandleBase;

  // Read synchronized bookkeeping after validation without exposing new production APIs.
  std::pair<size_t, size_t> canaryBookkeeping() {
    std::lock_guard<std::mutex> guard(canary_mutex_);
    return {succeeded_canary_keys_.size(), succeeded_canary_keys_bytes_};
  }

  // Seed prior successful 64-byte key fixtures near capacity. Boundary validations still execute
  // real guest code; avoiding thousands of disposable VMs keeps this a bounded unit test.
  void addSucceededKeyFixtures(size_t count) {
    std::lock_guard<std::mutex> guard(canary_mutex_);
    for (size_t i = 0; i < count; ++i) {
      auto key = std::to_string(i);
      key.resize(64, 'x'); // Distinct from the hexadecimal hashes of actual plugin keys.
      ASSERT_TRUE(succeeded_canary_keys_.insert(key).second);
      succeeded_canary_keys_bytes_ += key.size() + 64;
    }
  }
};

// Shared-base diagnostics must not introduce a test-only race during concurrent validation.
class SilentCanaryIntegration : public TestIntegration {
public:
  WasmVmIntegration *clone() override { return new SilentCanaryIntegration{}; }
  void trace(std::string_view /*message*/) override {}
  void error(std::string_view /*message*/) override {}
};

using QueueDeliveries = std::vector<std::pair<const WasmBase *, SharedQueueDequeueToken>>;

// The queue notifications of one VM. They run inline, unless `defer` holds them in `pending` until
// drain() runs them, as a worker's dispatcher would.
struct QueueObservations {
  bool defer = false;
  size_t posted = 0;
  std::vector<std::function<void()>> pending;
  // The VM and token of each onQueueReady call, and the id of the root context that received it.
  QueueDeliveries deliveries;
  std::vector<uint32_t> roots;
  // With `dequeue_one`, each onQueueReady call moves one item to `dequeued`.
  bool dequeue_one = false;
  std::vector<std::string> dequeued;

  void drain() {
    for (auto &callback : std::exchange(pending, {})) {
      callback();
    }
  }
};

class QueueRecordingContext : public TestContext {
public:
  QueueRecordingContext(WasmBase *wasm, const std::shared_ptr<PluginBase> &plugin,
                        std::shared_ptr<QueueObservations> observations)
      : TestContext(wasm, plugin), observations_(std::move(observations)) {}

  void onQueueReady(SharedQueueDequeueToken token) override {
    const DeferAfterCallActions actions(this); // As in ContextBase::onQueueReady().
    observations_->deliveries.emplace_back(wasm(), token);
    observations_->roots.push_back(id());
    std::string item;
    if (observations_->dequeue_one && dequeueSharedQueue(token, &item) == WasmResult::Ok) {
      observations_->dequeued.push_back(item);
    }
  }

private:
  std::shared_ptr<QueueObservations> observations_;
};

class QueueRecordingWasm : public TestWasm {
public:
  QueueRecordingWasm(std::unique_ptr<WasmVm> wasm_vm, std::string_view vm_id,
                     std::string_view vm_key = "")
      : TestWasm(std::move(wasm_vm), {}, vm_id, "", vm_key) {}

  QueueRecordingWasm(const std::shared_ptr<WasmHandleBase> &base_wasm_handle,
                     const WasmVmFactory &factory)
      : TestWasm(base_wasm_handle, factory) {}

  ContextBase *createRootContext(const std::shared_ptr<PluginBase> &plugin) override {
    return new QueueRecordingContext(this, plugin, observations);
  }

  CallOnThreadFunction callOnThreadFunction() override {
    return [observations = observations](const std::function<void()> &callback) {
      ++observations->posted;
      if (observations->defer) {
        observations->pending.push_back(callback);
      } else {
        callback();
      }
    };
  }

  // Shared, because a test can look at it after the VM is destroyed.
  const std::shared_ptr<QueueObservations> observations = std::make_shared<QueueObservations>();
};

struct ScopedWasmCacheCleanup {
  ScopedWasmCacheCleanup() { clearWasmCachesForTesting(); }
  ~ScopedWasmCacheCleanup() { clearWasmCachesForTesting(); }
};

// Registers a queue as a guest call on `context` would. The call's after-call actions run once it
// has returned.
WasmResult registerSharedQueueInCall(ContextBase *context, std::string_view queue_name,
                                     SharedQueueDequeueToken *token_ptr) {
  const DeferAfterCallActions actions(context);
  const SaveRestoreContext saved_context(context);
  return context->registerSharedQueue(queue_name, token_ptr);
}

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

// Two generations of one worker VM. A root of `older` registered the queue, then a rebuild made
// `newer` the current VM of the thread.
struct QueueGenerations {
  const std::string_view queue_name = "shared-queue";
  SharedQueueDequeueToken token = 0;
  // Holds the vm_id, and with it the queue, until the end of the test.
  std::shared_ptr<WasmHandleBase> base;
  std::shared_ptr<PluginHandleBase> older;
  std::shared_ptr<PluginHandleBase> newer;
  std::shared_ptr<QueueObservations> older_obs;
  std::shared_ptr<QueueObservations> newer_obs;
  ContextBase *older_root = nullptr;
  ContextBase *newer_root = nullptr;
};

void buildQueueGenerations(const std::string &engine, QueueGenerations *gens) {
  const std::string vm_key = "shared-queue-vm-key";
  const auto new_vm = [engine]() { return TestVm::makeVm(engine); };
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine,
                                                   "plugin_config", false, "plugin_key");
  const WasmHandleFactory wasm_factory = [new_vm](std::string_view key) {
    return std::make_shared<WasmHandleBase>(
        std::make_shared<QueueRecordingWasm>(new_vm(), "vm_id", key));
  };
  const WasmHandleCloneFactory clone_factory =
      [new_vm](const std::shared_ptr<WasmHandleBase> &base_wasm_handle) {
        return std::make_shared<WasmHandleBase>(
            std::make_shared<QueueRecordingWasm>(base_wasm_handle, new_vm));
      };
  gens->base = createWasm(vm_key, readTestWasmFile("abi_export.wasm"), plugin, wasm_factory,
                          clone_factory, false);
  ASSERT_TRUE(gens->base && gens->base->wasm());
  gens->older =
      getOrCreateThreadLocalPlugin(gens->base, plugin, clone_factory, makePluginHandleFactory());
  ASSERT_TRUE(gens->older && gens->older->wasm());
  gens->older_obs = dynamic_cast<QueueRecordingWasm &>(*gens->older->wasm()).observations;
  gens->older_root = gens->older->wasm()->getRootContext(plugin, false);
  ASSERT_NE(gens->older_root, nullptr);
  ASSERT_EQ(registerSharedQueueInCall(gens->older_root, gens->queue_name, &gens->token),
            WasmResult::Ok);

  gens->older->wasm()->setShouldRebuild(true);
  ASSERT_TRUE(gens->older->rebuild(gens->newer));
  ASSERT_TRUE(gens->newer && gens->newer->wasm());
  ASSERT_EQ(getThreadLocalWasm(vm_key), gens->newer->wasmHandle());
  gens->newer_obs = dynamic_cast<QueueRecordingWasm &>(*gens->newer->wasm()).observations;
  gens->newer_root = gens->newer->wasm()->getRootContext(plugin, false);
  ASSERT_NE(gens->newer_root, nullptr);
  // Each VM numbers its contexts from the same start, so the context id does not tell the roots
  // apart.
  ASSERT_EQ(gens->newer_root->id(), gens->older_root->id());
}

} // namespace

// Fail callbacks only used for WasmVMs - not available for NullVM.
TEST_P(TestVm, GetOrCreateThreadLocalWasmFailCallbacks) {
  const auto *const plugin_name = "plugin_name";
  const auto *const root_id = "root_id";
  const auto *const vm_id = "vm_id";
  const auto *const vm_config = "vm_config";
  const auto *const plugin_config = "plugin_config";
  const auto fail_open = false;

  // Create a plugin.
  const auto plugin = std::make_shared<PluginBase>(plugin_name, root_id, vm_id, engine_,
                                                   plugin_config, fail_open, "plugin_key");

  // Define callbacks.
  WasmHandleFactory wasm_handle_factory =
      [this, vm_id, vm_config](std::string_view vm_key) -> std::shared_ptr<WasmHandleBase> {
    auto base_wasm = std::make_shared<WasmBase>(makeVm(engine_), vm_id, vm_config, vm_key,
                                                std::unordered_map<std::string, std::string>{},
                                                AllowedCapabilitiesMap{});
    return std::make_shared<WasmHandleBase>(base_wasm);
  };

  WasmHandleCloneFactory wasm_handle_clone_factory =
      [this](const std::shared_ptr<WasmHandleBase> &base_wasm_handle)
      -> std::shared_ptr<WasmHandleBase> {
    auto wasm = std::make_shared<WasmBase>(
        base_wasm_handle, [this]() -> std::unique_ptr<WasmVm> { return makeVm(engine_); });
    return std::make_shared<WasmHandleBase>(wasm);
  };

  PluginHandleFactory plugin_handle_factory =
      [](const std::shared_ptr<WasmHandleBase> &base_wasm,
         const std::shared_ptr<PluginBase> &plugin) -> std::shared_ptr<PluginHandleBase> {
    return std::make_shared<PluginHandleBase>(base_wasm, plugin);
  };

  // Read the minimal loadable binary.
  auto source = readTestWasmFile("abi_export.wasm");

  // Create base Wasm via createWasm.
  auto base_wasm_handle =
      createWasm("vm_key", source, plugin, wasm_handle_factory, wasm_handle_clone_factory, false);
  ASSERT_TRUE(base_wasm_handle && base_wasm_handle->wasm());

  // Create a thread local plugin.
  auto thread_local_plugin = getOrCreateThreadLocalPlugin(
      base_wasm_handle, plugin, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(thread_local_plugin && thread_local_plugin->plugin());
  // If the VM is not failed, same WasmBase should be used for the same configuration.
  ASSERT_EQ(getOrCreateThreadLocalPlugin(base_wasm_handle, plugin, wasm_handle_clone_factory,
                                         plugin_handle_factory)
                ->wasm(),
            thread_local_plugin->wasm());

  // Cause runtime crash.
  thread_local_plugin->wasm()->wasm_vm()->fail(FailState::RuntimeError, "runtime error msg");
  ASSERT_TRUE(thread_local_plugin->wasm()->isFailed());
  // the Base Wasm should not be affected by cloned ones.
  ASSERT_FALSE(base_wasm_handle->wasm()->isFailed());

  // Create another thread local plugin with the same configuration.
  // This one should not end up using the failed VM.
  auto thread_local_plugin2 = getOrCreateThreadLocalPlugin(
      base_wasm_handle, plugin, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(thread_local_plugin2 && thread_local_plugin2->plugin());
  ASSERT_FALSE(thread_local_plugin2->wasm()->isFailed());
  // Verify the pointer to WasmBase is different from the failed one.
  ASSERT_NE(thread_local_plugin2->wasm(), thread_local_plugin->wasm());

  // Cause runtime crash again.
  thread_local_plugin2->wasm()->wasm_vm()->fail(FailState::RuntimeError, "runtime error msg");
  ASSERT_TRUE(thread_local_plugin2->wasm()->isFailed());
  // the Base Wasm should not be affected by cloned ones.
  ASSERT_FALSE(base_wasm_handle->wasm()->isFailed());

  // This time, create another thread local plugin with *different* plugin key for the same vm_key.
  // This one also should not end up using the failed VM.
  const auto plugin2 = std::make_shared<PluginBase>(plugin_name, root_id, vm_id, engine_,
                                                    plugin_config, fail_open, "another_plugin_key");
  auto thread_local_plugin3 = getOrCreateThreadLocalPlugin(
      base_wasm_handle, plugin2, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(thread_local_plugin3 && thread_local_plugin3->plugin());
  ASSERT_FALSE(thread_local_plugin3->wasm()->isFailed());
  // Verify the pointer to WasmBase is different from the failed one.
  ASSERT_NE(thread_local_plugin3->wasm(), thread_local_plugin->wasm());
  ASSERT_NE(thread_local_plugin3->wasm(), thread_local_plugin2->wasm());
}

TEST_P(TestVm, ThreadLocalPluginFailuresBelongToClone) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  std::shared_ptr<WasmHandleBase> last_clone;
  const auto clone_factory = makeControlledCloneFactory(new_vm, state, &last_clone);
  const auto plugin_factory = makePluginHandleFactory();
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine_,
                                                   "plugin_config", false, "plugin_key");
  const auto configure_plugin = std::make_shared<PluginBase>(
      "plugin_name", "root_id", "vm_id", engine_, "other_config", false, "plugin_key");
  const std::string vm_key = "thread-local-failure-vm-key";
  auto base_handle = createWasm(vm_key, readTestWasmFile("abi_export.wasm"), plugin,
                                makeControlledWasmFactory(new_vm, state, "vm_id", "vm_config"),
                                clone_factory, false);
  ASSERT_TRUE(base_handle && base_handle->wasm());
  last_clone.reset();

  state->fail_start = true;
  EXPECT_EQ(getOrCreateThreadLocalPlugin(base_handle, plugin, clone_factory, plugin_factory),
            nullptr);
  ASSERT_TRUE(last_clone && last_clone->wasm());
  const auto start_failed_clone = last_clone;
  EXPECT_EQ(start_failed_clone->wasm()->fail_state(), FailState::StartFailed);
  EXPECT_FALSE(base_handle->wasm()->isFailed());
  EXPECT_EQ(getThreadLocalWasm(vm_key), nullptr);

  state->fail_start = false;
  auto healthy_plugin =
      getOrCreateThreadLocalPlugin(base_handle, plugin, clone_factory, plugin_factory);
  ASSERT_TRUE(healthy_plugin && healthy_plugin->wasm());
  EXPECT_NE(healthy_plugin->wasmHandle(), start_failed_clone);

  const auto configure_failed_clone = healthy_plugin->wasmHandle();
  state->fail_configure = true;
  EXPECT_EQ(
      getOrCreateThreadLocalPlugin(base_handle, configure_plugin, clone_factory, plugin_factory),
      nullptr);
  EXPECT_EQ(configure_failed_clone->wasm()->fail_state(), FailState::ConfigureFailed);
  EXPECT_FALSE(base_handle->wasm()->isFailed());
  EXPECT_EQ(getThreadLocalWasm(vm_key), nullptr);

  state->fail_configure = false;
  auto replacement =
      getOrCreateThreadLocalPlugin(base_handle, configure_plugin, clone_factory, plugin_factory);
  ASSERT_TRUE(replacement && replacement->wasm());
  EXPECT_NE(replacement->wasmHandle(), configure_failed_clone);
  clearWasmCachesForTesting();
}

TEST_P(TestVm, EveryNonOkFailureEvictsOnlyItsGeneration) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  const auto clone_factory = makeControlledCloneFactory(new_vm, state);
  const auto plugin_factory = makePluginHandleFactory();
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine_,
                                                   "plugin_config", false, "plugin_key");
  const std::string vm_key = "all-fail-states-vm-key";
  auto base_handle = createWasm(vm_key, readTestWasmFile("abi_export.wasm"), plugin,
                                makeControlledWasmFactory(new_vm, state, "vm_id", "vm_config"),
                                clone_factory, false);
  ASSERT_TRUE(base_handle && base_handle->wasm());

  const FailState failure_states[] = {
      FailState::UnableToCreateVm,       FailState::UnableToCloneVm, FailState::MissingFunction,
      FailState::UnableToInitializeCode, FailState::StartFailed,     FailState::ConfigureFailed,
      FailState::RuntimeError,           FailState::RecoverError,
  };
  auto current = getOrCreateThreadLocalPlugin(base_handle, plugin, clone_factory, plugin_factory);
  ASSERT_TRUE(current && current->wasm());
  for (const auto fail_state : failure_states) {
    const auto failed_handle = current->wasmHandle();
    current->wasm()->wasm_vm()->fail(fail_state, "injected terminal failure");
    EXPECT_EQ(getThreadLocalWasm(vm_key), nullptr);
    auto replacement =
        getOrCreateThreadLocalPlugin(base_handle, plugin, clone_factory, plugin_factory);
    ASSERT_TRUE(replacement && replacement->wasm());
    EXPECT_NE(replacement->wasmHandle(), failed_handle);
    current = std::move(replacement);
  }
  EXPECT_FALSE(base_handle->wasm()->isFailed());

  // Build two newer generations, then deliver failures from both retired generations. Both the
  // Wasm and plugin caches must continue to point at the newest generation.
  const auto generation_a = current;
  generation_a->wasm()->setShouldRebuild(true);
  std::shared_ptr<PluginHandleBase> generation_b;
  ASSERT_TRUE(generation_a->rebuild(generation_b));
  ASSERT_TRUE(generation_b && generation_b->wasm());
  generation_b->wasm()->setShouldRebuild(true);
  std::shared_ptr<PluginHandleBase> generation_c;
  ASSERT_TRUE(generation_b->rebuild(generation_c));
  ASSERT_TRUE(generation_c && generation_c->wasm());

  generation_a->wasm()->wasm_vm()->fail(FailState::RuntimeError, "delayed generation A failure");
  generation_b->wasm()->wasm_vm()->fail(FailState::RecoverError, "delayed generation B failure");
  EXPECT_EQ(getThreadLocalWasm(vm_key), generation_c->wasmHandle());
  EXPECT_EQ(getOrCreateThreadLocalPlugin(base_handle, plugin, clone_factory, plugin_factory),
            generation_c);
  clearWasmCachesForTesting();
}

TEST_P(TestVm, RecoverFailuresBelongToNewCloneAndCallbacksStayBalanced) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  std::shared_ptr<WasmHandleBase> last_clone;
  const auto clone_factory = makeControlledCloneFactory(new_vm, state, &last_clone);
  const auto plugin_factory = makePluginHandleFactory();
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine_,
                                                   "plugin_config", false, "plugin_key");
  const std::string vm_key = "recover-failure-vm-key";
  auto base_handle = createWasm(vm_key, readTestWasmFile("abi_export.wasm"), plugin,
                                makeControlledWasmFactory(new_vm, state, "vm_id", "vm_config"),
                                clone_factory, false);
  ASSERT_TRUE(base_handle && base_handle->wasm());
  auto original = getOrCreateThreadLocalPlugin(base_handle, plugin, clone_factory, plugin_factory);
  ASSERT_TRUE(original && original->wasm());
  const auto original_wasm = original->wasmHandle();
  original_wasm->wasm()->setShouldRebuild(true);

  state->clone_result = CloneResult::ReturnNull;
  last_clone.reset();
  std::shared_ptr<PluginHandleBase> rebuilt;
  EXPECT_FALSE(original->rebuild(rebuilt));
  EXPECT_EQ(rebuilt, nullptr);
  EXPECT_EQ(last_clone, nullptr);
  EXPECT_FALSE(base_handle->wasm()->isFailed());
  EXPECT_FALSE(original_wasm->wasm()->isFailed());

  state->clone_result = CloneResult::Uninitializable;
  EXPECT_FALSE(original->rebuild(rebuilt));
  ASSERT_TRUE(last_clone && last_clone->wasm());
  EXPECT_EQ(last_clone->wasm()->fail_state(), FailState::RecoverError);
  EXPECT_FALSE(base_handle->wasm()->isFailed());
  EXPECT_FALSE(original_wasm->wasm()->isFailed());

  state->clone_result = CloneResult::Normal;
  state->fail_start = true;
  EXPECT_FALSE(original->rebuild(rebuilt));
  ASSERT_TRUE(last_clone && last_clone->wasm());
  EXPECT_EQ(last_clone->wasm()->fail_state(), FailState::RecoverError);
  EXPECT_FALSE(base_handle->wasm()->isFailed());
  EXPECT_FALSE(original_wasm->wasm()->isFailed());

  state->fail_start = false;
  ASSERT_TRUE(original->rebuild(rebuilt));
  ASSERT_TRUE(rebuilt && rebuilt->wasm());
  const auto recovered_after_start = rebuilt;

  recovered_after_start->wasm()->setShouldRebuild(true);
  state->fail_configure = true;
  rebuilt.reset();
  EXPECT_FALSE(recovered_after_start->rebuild(rebuilt));
  ASSERT_TRUE(last_clone && last_clone->wasm());
  EXPECT_EQ(last_clone->wasm()->fail_state(), FailState::RecoverError);
  EXPECT_FALSE(base_handle->wasm()->isFailed());
  EXPECT_FALSE(recovered_after_start->wasm()->isFailed());

  state->fail_configure = false;
  ASSERT_TRUE(recovered_after_start->rebuild(rebuilt));
  ASSERT_TRUE(rebuilt && rebuilt->wasm());

  const auto final_wasm = rebuilt->wasmHandle();
  const std::string callback_key = vm_key + "||" + plugin->key();
  bool stale_callback_ran = false;
  final_wasm->wasm()->wasm_vm()->addFailCallback(
      callback_key, [&stale_callback_ran](FailState) { stale_callback_ran = true; });
  rebuilt.reset();
  final_wasm->wasm()->wasm_vm()->fail(FailState::RuntimeError, "post-destruction failure");
  EXPECT_FALSE(stale_callback_ran);
  clearWasmCachesForTesting();
}

TEST_P(TestVm, WorkerCloneAndInitializeFailuresDoNotContaminateBase) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  std::shared_ptr<WasmHandleBase> last_clone;
  const auto clone_factory = makeControlledCloneFactory(new_vm, state, &last_clone);
  const auto plugin_factory = makePluginHandleFactory();
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine_,
                                                   "plugin_config", false, "plugin_key");
  const auto wasm_factory = makeControlledWasmFactory(new_vm, state, "vm_id", "vm_config");
  const auto source = readTestWasmFile("abi_export.wasm");

  struct FailureCase {
    const char *name;
    CloneResult clone_result;
    FailState expected;
  };
  const FailureCase cases[] = {
      {"clone-null", CloneResult::ReturnNull, FailState::UnableToCloneVm},
      {"wasm-null", CloneResult::NullWasm, FailState::UnableToCreateVm},
      {"construction-failure", CloneResult::Uninitializable, FailState::UnableToCreateVm},
      {"initialize-failure-without-state", CloneResult::InitializeFailureWithoutState,
       FailState::UnableToInitializeCode},
      {"initialize-runtime-error", CloneResult::InitializeRuntimeError, FailState::RuntimeError},
  };

  for (const auto &test_case : cases) {
    *state = ControlledFailureState{};
    const std::string vm_key = std::string("worker-failure-isolation-") + test_case.name;
    auto base_handle = createWasm(vm_key, source, plugin, wasm_factory, clone_factory, false);
    ASSERT_TRUE(base_handle && base_handle->wasm()) << test_case.name;
    last_clone.reset();
    state->clone_result = test_case.clone_result;

    const auto failed =
        getOrCreateThreadLocalPluginWithResult(base_handle, plugin, clone_factory, plugin_factory);
    EXPECT_EQ(failed.handle, nullptr) << test_case.name;
    EXPECT_EQ(failed.fail_state, test_case.expected) << test_case.name;
    EXPECT_EQ(base_handle->wasm()->fail_state(), FailState::Ok) << test_case.name;
    EXPECT_FALSE(base_handle->wasm()->isFailed()) << test_case.name;
    EXPECT_EQ(getThreadLocalWasm(vm_key), nullptr) << test_case.name;

    const auto failed_clone = last_clone;
    if (test_case.clone_result == CloneResult::ReturnNull) {
      EXPECT_EQ(failed_clone, nullptr) << test_case.name;
    } else if (test_case.clone_result == CloneResult::NullWasm) {
      ASSERT_TRUE(failed_clone) << test_case.name;
      EXPECT_EQ(failed_clone->wasm(), nullptr) << test_case.name;
    } else {
      ASSERT_TRUE(failed_clone && failed_clone->wasm()) << test_case.name;
      EXPECT_EQ(failed_clone->wasm()->fail_state(), test_case.expected) << test_case.name;
    }

    state->clone_result = CloneResult::Normal;
    auto reused_base = createWasm(vm_key, source, plugin, wasm_factory, clone_factory, false);
    ASSERT_TRUE(reused_base && reused_base->wasm()) << test_case.name;
    EXPECT_EQ(reused_base, base_handle) << test_case.name;
    EXPECT_EQ(reused_base->wasm()->fail_state(), FailState::Ok) << test_case.name;
    EXPECT_FALSE(reused_base->wasm()->isFailed()) << test_case.name;

    const auto recovered =
        getOrCreateThreadLocalPluginWithResult(reused_base, plugin, clone_factory, plugin_factory);
    ASSERT_TRUE(recovered.handle && recovered.handle->wasm()) << test_case.name;
    EXPECT_EQ(recovered.fail_state, FailState::Ok) << test_case.name;
    EXPECT_EQ(getThreadLocalWasm(vm_key), recovered.handle->wasmHandle()) << test_case.name;
    if (failed_clone) {
      EXPECT_NE(recovered.handle->wasmHandle(), failed_clone) << test_case.name;
    }
  }
  clearWasmCachesForTesting();
}

TEST_P(TestVm, PluginHandleDestructionAfterKillIsSilent) {
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine_,
                                                   "plugin_config", false, "plugin_key");
  auto wasm = std::make_shared<WasmBase>(makeVm(engine_), "vm_id", "vm_config", "kill-safe-vm-key",
                                         std::unordered_map<std::string, std::string>{},
                                         AllowedCapabilitiesMap{});
  auto wasm_handle = std::make_shared<WasmHandleBase>(std::move(wasm));
  auto plugin_handle = std::make_shared<PluginHandleBase>(wasm_handle, plugin);
  wasm_handle->kill();

  testing::internal::CaptureStderr();
  plugin_handle.reset();
  EXPECT_TRUE(testing::internal::GetCapturedStderr().empty());
}

TEST_P(TestVm, WasmBaseFailKeepsHostErrorHook) {
  auto wasm = std::make_shared<ErrorRecordingWasm>(
      makeVm(engine_), "vm_id", "vm_config", "error-hook-vm-key",
      std::unordered_map<std::string, std::string>{}, AllowedCapabilitiesMap{});

  wasm->fail(FailState::RuntimeError, "host error hook");
  EXPECT_EQ(wasm->fail_state(), FailState::RuntimeError);
  EXPECT_EQ(wasm->last_error, "host error hook");
}

TEST_P(TestVm, ThreadLocalPluginResultReturnsHandleForSuccessAndCacheHit) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  const auto clone_factory = makeControlledCloneFactory(new_vm, state);
  const auto plugin_factory = makePluginHandleFactory();
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine_,
                                                   "plugin_config", false, "plugin_key");
  auto base_handle = createWasm(
      "result-success-vm-key", readTestWasmFile("abi_export.wasm"), plugin,
      makeControlledWasmFactory(new_vm, state, "vm_id", "vm_config"), clone_factory, false);
  ASSERT_TRUE(base_handle && base_handle->wasm());

  const auto created =
      getOrCreateThreadLocalPluginWithResult(base_handle, plugin, clone_factory, plugin_factory);
  ASSERT_TRUE(created.handle);
  EXPECT_EQ(created.fail_state, FailState::Ok);

  const auto cached =
      getOrCreateThreadLocalPluginWithResult(base_handle, plugin, clone_factory, plugin_factory);
  EXPECT_EQ(cached.handle, created.handle);
  EXPECT_EQ(cached.fail_state, FailState::Ok);
  EXPECT_EQ(getOrCreateThreadLocalPlugin(base_handle, plugin, clone_factory, plugin_factory),
            created.handle);
  clearWasmCachesForTesting();
}

TEST_P(TestVm, ThreadLocalPluginResultPreservesFailureReason) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  std::shared_ptr<WasmHandleBase> last_clone;
  const auto clone_factory = makeControlledCloneFactory(new_vm, state, &last_clone);
  const auto plugin_factory = makePluginHandleFactory();
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", "vm_id", engine_,
                                                   "plugin_config", false, "plugin_key");
  const auto wasm_factory = makeControlledWasmFactory(new_vm, state, "vm_id", "vm_config");
  const auto source = readTestWasmFile("abi_export.wasm");

  struct FailureCase {
    const char *vm_key;
    CloneResult clone_result;
    bool fail_start;
    bool fail_configure;
    bool trap_start;
    bool trap_configure;
    FailState expected;
  };
  const FailureCase cases[] = {
      {"result-clone-null", CloneResult::ReturnNull, false, false, false, false,
       FailState::UnableToCloneVm},
      {"result-wasm-null", CloneResult::NullWasm, false, false, false, false,
       FailState::UnableToCreateVm},
      {"result-construction-failure", CloneResult::Uninitializable, false, false, false, false,
       FailState::UnableToCreateVm},
      {"result-initialize-failure", CloneResult::InitializeFailure, false, false, false, false,
       FailState::UnableToInitializeCode},
      {"result-initialize-fallback", CloneResult::InitializeFailureWithoutState, false, false,
       false, false, FailState::UnableToInitializeCode},
      {"result-initialize-runtime-error", CloneResult::InitializeRuntimeError, false, false, false,
       false, FailState::RuntimeError},
      {"result-start-rejected", CloneResult::Normal, true, false, false, false,
       FailState::StartFailed},
      {"result-configure-rejected", CloneResult::Normal, false, true, false, false,
       FailState::ConfigureFailed},
      {"result-start-trap", CloneResult::Normal, false, false, true, false,
       FailState::RuntimeError},
      {"result-configure-trap", CloneResult::Normal, false, false, false, true,
       FailState::RuntimeError},
  };

  for (const auto &test_case : cases) {
    *state = ControlledFailureState{};
    auto base_handle =
        createWasm(test_case.vm_key, source, plugin, wasm_factory, clone_factory, false);
    ASSERT_TRUE(base_handle && base_handle->wasm()) << test_case.vm_key;
    last_clone.reset();
    state->clone_result = test_case.clone_result;
    state->fail_start = test_case.fail_start;
    state->fail_configure = test_case.fail_configure;
    state->trap_start = test_case.trap_start;
    state->trap_configure = test_case.trap_configure;

    const auto result =
        getOrCreateThreadLocalPluginWithResult(base_handle, plugin, clone_factory, plugin_factory);
    EXPECT_EQ(result.handle, nullptr) << test_case.vm_key;
    EXPECT_EQ(result.fail_state, test_case.expected) << test_case.vm_key;
    EXPECT_NE(result.fail_state, FailState::Ok) << test_case.vm_key;
    EXPECT_EQ(getThreadLocalWasm(test_case.vm_key), nullptr) << test_case.vm_key;
    EXPECT_EQ(base_handle->wasm()->fail_state(), FailState::Ok) << test_case.vm_key;
    EXPECT_FALSE(base_handle->wasm()->isFailed()) << test_case.vm_key;
    if (test_case.clone_result == CloneResult::ReturnNull) {
      EXPECT_EQ(last_clone, nullptr) << test_case.vm_key;
    } else if (test_case.clone_result == CloneResult::NullWasm) {
      ASSERT_TRUE(last_clone) << test_case.vm_key;
      EXPECT_EQ(last_clone->wasm(), nullptr) << test_case.vm_key;
    } else {
      ASSERT_TRUE(last_clone && last_clone->wasm()) << test_case.vm_key;
      EXPECT_EQ(last_clone->wasm()->fail_state(), test_case.expected) << test_case.vm_key;
    }
  }
  clearWasmCachesForTesting();
}

// Recover  only used for WasmVMs - not available for NullVM.
TEST_P(TestVm, RecoverCrashedThreadLocalWasm) {
  const auto *const plugin_name = "plugin_name";
  const auto *const root_id = "root_id";
  const auto *const vm_id = "vm_id";
  const auto *const vm_config = "vm_config";
  const auto *const plugin_config = "plugin_config";
  const auto fail_open = false;

  // Create a plugin.
  const auto plugin = std::make_shared<PluginBase>(plugin_name, root_id, vm_id, engine_,
                                                   plugin_config, fail_open, "plugin_key");

  // Define callbacks.
  WasmHandleFactory wasm_handle_factory =
      [this, vm_id, vm_config](std::string_view vm_key) -> std::shared_ptr<WasmHandleBase> {
    auto base_wasm = std::make_shared<WasmBase>(makeVm(engine_), vm_id, vm_config, vm_key,
                                                std::unordered_map<std::string, std::string>{},
                                                AllowedCapabilitiesMap{});
    return std::make_shared<WasmHandleBase>(base_wasm);
  };

  WasmHandleCloneFactory wasm_handle_clone_factory =
      [this](const std::shared_ptr<WasmHandleBase> &base_wasm_handle)
      -> std::shared_ptr<WasmHandleBase> {
    auto wasm = std::make_shared<WasmBase>(
        base_wasm_handle, [this]() -> std::unique_ptr<WasmVm> { return makeVm(engine_); });
    return std::make_shared<WasmHandleBase>(wasm);
  };

  PluginHandleFactory plugin_handle_factory =
      [](const std::shared_ptr<WasmHandleBase> &base_wasm,
         const std::shared_ptr<PluginBase> &plugin) -> std::shared_ptr<PluginHandleBase> {
    return std::make_shared<PluginHandleBase>(base_wasm, plugin);
  };

  // Read the minimal loadable binary.
  auto source = readTestWasmFile("abi_export.wasm");

  // Create base Wasm via createWasm.
  auto base_wasm_handle =
      createWasm("vm_key", source, plugin, wasm_handle_factory, wasm_handle_clone_factory, false);
  ASSERT_TRUE(base_wasm_handle && base_wasm_handle->wasm());

  // Create a thread local plugin.
  auto plugin_handle = getOrCreateThreadLocalPlugin(
      base_wasm_handle, plugin, wasm_handle_clone_factory, plugin_handle_factory);
  // Cause runtime crash.
  plugin_handle->wasm()->wasm_vm()->fail(FailState::RuntimeError, "runtime error msg");
  ASSERT_TRUE(plugin_handle->wasm()->isFailed());

  // do recover.
  std::shared_ptr<PluginHandleBase> new_plugin_handle;
  ASSERT_TRUE(plugin_handle->rebuild(new_plugin_handle));
  // Verify recover success.
  ASSERT_FALSE(new_plugin_handle->wasm()->isFailed());
  // Verify the pointer to WasmBase is different from the crashed one.
  ASSERT_NE(new_plugin_handle->wasm(), plugin_handle->wasm());

  // Cause runtime crash again.
  new_plugin_handle->wasm()->wasm_vm()->fail(FailState::RuntimeError, "runtime error msg");
  ASSERT_TRUE(new_plugin_handle->wasm()->isFailed());
  // Do recover again.
  std::shared_ptr<PluginHandleBase> new_plugin_handle2;
  ASSERT_TRUE(new_plugin_handle->rebuild(new_plugin_handle2));
  // Verify recover again success.
  ASSERT_FALSE(new_plugin_handle2->wasm()->isFailed());
  // Verify the pointer to WasmBase is different from the crashed one.
  ASSERT_NE(new_plugin_handle2->wasm(), new_plugin_handle->wasm());

  // This time, create another thread local plugin with *different* plugin key for the same vm_key.
  // This one should reuse the recovered VM.
  const auto another_plugin = std::make_shared<PluginBase>(
      plugin_name, root_id, vm_id, engine_, plugin_config, fail_open, "another_plugin_key");
  auto another_handle = getOrCreateThreadLocalPlugin(
      base_wasm_handle, another_plugin, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(another_handle && another_handle->plugin());
  ASSERT_FALSE(another_handle->wasm()->isFailed());
  // Verify the pointer to WasmBase is same with recovered one
  ASSERT_EQ(another_handle->wasm(), new_plugin_handle2->wasm());
  // Verify plugin handle is different
  ASSERT_NE(another_handle, new_plugin_handle2);

  // Cause runtime crash again.
  new_plugin_handle2->wasm()->wasm_vm()->fail(FailState::RuntimeError, "runtime error msg");
  ASSERT_TRUE(new_plugin_handle2->wasm()->isFailed());
  // Create another thread local plugin with *different* plugin key before recover.
  // This one also should not end up using the failed VM.
  auto another_handle2 = getOrCreateThreadLocalPlugin(
      base_wasm_handle, another_plugin, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(another_handle2 && another_handle2->plugin());
  ASSERT_FALSE(another_handle2->wasm()->isFailed());
  // Verify the pointer to WasmBase is different from the failed one.
  ASSERT_NE(another_handle2->wasm(), new_plugin_handle2->wasm());
  // Do recover again.
  std::shared_ptr<PluginHandleBase> new_plugin_handle3;
  ASSERT_TRUE(new_plugin_handle2->rebuild(new_plugin_handle3));
  // Verify the pointer to WasmBase is different from the crashed one.
  ASSERT_NE(new_plugin_handle3->wasm(), new_plugin_handle2->wasm());

  // Cause the another plugin with same vm_key crash.
  another_handle2->wasm()->wasm_vm()->fail(FailState::RuntimeError, "runtime error msg");
  ASSERT_TRUE(another_handle2->wasm()->isFailed());
  // Do recover again
  std::shared_ptr<PluginHandleBase> new_another_handle2;
  ASSERT_TRUE(another_handle2->rebuild(new_another_handle2));
  // Verify the pointer to WasmBase is different from the crashed one.
  ASSERT_NE(new_another_handle2->wasm(), another_handle2->wasm());

  // Cause the another plugin crash again
  new_another_handle2->wasm()->wasm_vm()->fail(FailState::RuntimeError, "runtime error msg");
  ASSERT_TRUE(new_another_handle2->wasm()->isFailed());
  // Create thread local plugin with same plugin key
  auto another_handle3 = getOrCreateThreadLocalPlugin(
      base_wasm_handle, another_plugin, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(another_handle3 && another_handle3->plugin());
  ASSERT_FALSE(another_handle3->wasm()->isFailed());
  // Verify the pointer to WasmBase is different from the failed one.
  ASSERT_NE(another_handle3->wasm(), new_another_handle2->wasm());
  // Do recover again.
  std::shared_ptr<PluginHandleBase> new_another_handle3;
  ASSERT_TRUE(new_another_handle2->rebuild(new_another_handle3));
  // Recover should reuse the plugin handle
  ASSERT_EQ(new_another_handle3, another_handle3);
}

// An explicit target bypasses stale legacy hits and configures the complete plugin once.
TEST_P(TestVm, TargetGenerationReusesOwnerWithCompleteConfiguration) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  size_t clones = 0;
  const auto original_clone = makeControlledCloneFactory(new_vm, state);
  const WasmHandleCloneFactory clone = [&](const std::shared_ptr<WasmHandleBase> &base) {
    ++clones;
    return original_clone(base);
  };
  const auto factory = makePluginHandleFactory();
  const auto k0 = std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "key");
  const auto k1 = std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K1", false, "key");
  const auto base =
      createWasm("generation-configuration", readTestWasmFile("abi_export.wasm"), k0,
                 makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
  ASSERT_TRUE(base);
  auto p0 = getOrCreateThreadLocalPlugin(base, k0, clone, factory);
  auto p1 = getOrCreateThreadLocalPlugin(base, k1, clone, factory);
  ASSERT_TRUE(p0 && p1);
  const auto w0 = p0->wasmHandle();
  ASSERT_EQ(w0, p1->wasmHandle());
  w0->wasm()->setShouldRebuild(true);
  std::shared_ptr<PluginHandleBase> p0_new;
  ASSERT_TRUE(p0->rebuild(p0_new));
  ASSERT_TRUE(p0_new);
  const auto w1 = p0_new->wasmHandle();
  ASSERT_NE(w0, w1);
  w0->wasm()->setShouldRebuild(false);
  EXPECT_EQ(getOrCreateThreadLocalPlugin(base, k1, clone, factory), p1);
  const auto before_clones = clones;
  const auto target = getOrCreateThreadLocalPluginForWasmWithResult(base, k1, w1, factory);
  ASSERT_TRUE(target.handle);
  EXPECT_EQ(target.handle->wasmHandle(), w1);
  EXPECT_EQ(target.handle->plugin(), k1);
  EXPECT_NE(target.handle, p1);
  const auto before_starts = state->starts;
  const auto before_configures = state->configures;
  for (size_t i = 0; i < 5; ++i) {
    EXPECT_EQ(getOrCreateThreadLocalPluginForWasmWithResult(base, k1, w1, factory).handle,
              target.handle);
  }
  EXPECT_EQ(clones, before_clones);
  EXPECT_EQ(state->starts, before_starts);
  EXPECT_EQ(state->configures, before_configures);
  const auto k2 = std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K2", false, "key");
  const auto first = getOrCreateThreadLocalPlugin(base, k2, clone, factory);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->wasmHandle(), w1);
  EXPECT_EQ(first->plugin(), k2);
  clearWasmCachesForTesting();
}

// A restored VM must reuse its request-only owner after the latest slot was overwritten.
TEST_P(TestVm, RestoredGenerationReusesRequestOnlyPluginOwner) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  const auto clone = makeControlledCloneFactory(new_vm, state);
  const auto factory = makePluginHandleFactory();
  const auto k0 = std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "key");
  const auto k1 = std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K1", false, "key");
  const auto base =
      createWasm("request-only-index", readTestWasmFile("abi_export.wasm"), k0,
                 makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
  auto request_owner = getOrCreateThreadLocalPlugin(base, k0, clone, factory);
  auto survivor = getOrCreateThreadLocalPlugin(base, k1, clone, factory);
  ASSERT_TRUE(request_owner && survivor);
  auto *const original_owner = request_owner.get();
  auto *const original_root = request_owner->wasm()->getRootContext(k0, false);
  ASSERT_NE(original_root, nullptr);
  std::weak_ptr<PluginHandleBase> old_owner = request_owner;
  std::weak_ptr<WasmHandleBase> old_vm = request_owner->wasmHandle();
  request_owner->wasm()->setShouldRebuild(true);
  std::shared_ptr<PluginHandleBase> initiator;
  ASSERT_TRUE(request_owner->rebuild(initiator));
  ASSERT_TRUE(initiator);
  std::weak_ptr<WasmHandleBase> w1 = initiator->wasmHandle();
  initiator.reset();
  ASSERT_TRUE(w1.expired());
  EXPECT_EQ(getThreadLocalWasm("request-only-index"), nullptr);
  survivor->wasm()->setShouldRebuild(false);
  const auto starts = state->starts;
  const auto configures = state->configures;
  ASSERT_EQ(registerThreadLocalWasmIfAbsent(survivor->wasmHandle()), survivor->wasmHandle());
  auto restored = getOrCreateThreadLocalPlugin(base, k0, clone, factory);
  ASSERT_TRUE(restored);
  EXPECT_EQ(restored.get(), original_owner);
  EXPECT_EQ(restored->wasm()->getRootContext(k0, false), original_root);
  EXPECT_EQ(state->starts, starts);
  EXPECT_EQ(state->configures, configures);
  const auto shutdowns = state->shutdowns;
  request_owner.reset();
  EXPECT_EQ(state->shutdowns, shutdowns);
  EXPECT_EQ(restored->wasm()->getRootContext(k0, false), original_root);
  restored.reset();
  EXPECT_TRUE(old_owner.expired());
  EXPECT_EQ(survivor->wasm()->getRootContext(k0, false), nullptr);
  survivor.reset();
  EXPECT_TRUE(old_vm.expired());
  EXPECT_EQ(getThreadLocalWasm("request-only-index"), nullptr);
  clearWasmCachesForTesting();
}

// Recovery honors the supplied VM and preserves its existing root owner.
TEST_P(TestVm, RecoveryCallbackRespectsTargetAndRequestOnlyOwner) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  const auto clone = makeControlledCloneFactory(new_vm, state);
  const auto factory = makePluginHandleFactory();
  const auto plugin =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "key");
  const auto base =
      createWasm("recovery-target-index", readTestWasmFile("abi_export.wasm"), plugin,
                 makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
  auto request_owner = getOrCreateThreadLocalPlugin(base, plugin, clone, factory);
  ASSERT_TRUE(request_owner);
  request_owner->wasm()->setShouldRebuild(true);
  std::shared_ptr<PluginHandleBase> newer;
  ASSERT_TRUE(request_owner->rebuild(newer));
  ASSERT_TRUE(newer);
  request_owner->wasm()->setShouldRebuild(false);
  std::weak_ptr<WasmHandleBase> original_vm = request_owner->wasmHandle();
  newer->wasmHandle()->setRecoverVmCallback([original_vm]() { return original_vm.lock(); });
  const auto starts = state->starts;
  const auto configures = state->configures;
  std::shared_ptr<PluginHandleBase> restored;
  ASSERT_TRUE(newer->rebuild(restored));
  EXPECT_EQ(restored, request_owner);
  EXPECT_EQ(state->starts, starts);
  EXPECT_EQ(state->configures, configures);
  clearWasmCachesForTesting();
}

// Registration prefers current, rejects invalid workers, and never retains a VM strongly.
TEST_P(TestVm, MissingGenerationRegistrationHonorsWorkerOwnership) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  const auto clone = makeControlledCloneFactory(new_vm, state);
  const auto factory = makePluginHandleFactory();
  const auto plugin =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "key");
  const auto base =
      createWasm("registration-owner", readTestWasmFile("abi_export.wasm"), plugin,
                 makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
  auto original = getOrCreateThreadLocalPlugin(base, plugin, clone, factory);
  ASSERT_TRUE(original);
  original->wasm()->setShouldRebuild(true);
  std::shared_ptr<PluginHandleBase> newer;
  ASSERT_TRUE(original->rebuild(newer));
  ASSERT_TRUE(newer);
  EXPECT_EQ(registerThreadLocalWasmIfAbsent(original->wasmHandle()), newer->wasmHandle());
  EXPECT_EQ(registerThreadLocalWasmIfAbsent(base), nullptr);
  EXPECT_EQ(registerThreadLocalWasmIfAbsent(nullptr), nullptr);
  const auto uninitialized = clone(base);
  EXPECT_EQ(registerThreadLocalWasmIfAbsent(uninitialized), nullptr);
  const auto invalid = std::make_shared<WasmHandleBase>(nullptr);
  EXPECT_EQ(registerThreadLocalWasmIfAbsent(invalid), nullptr);
  std::thread foreign([&]() {
    EXPECT_EQ(registerThreadLocalWasmIfAbsent(original->wasmHandle()), nullptr);
    EXPECT_EQ(
        getOrCreateThreadLocalPluginForWasmWithResult(base, plugin, original->wasmHandle(), factory)
            .handle,
        nullptr);
  });
  foreign.join();
  original->wasm()->wasm_vm()->fail(FailState::RuntimeError, "late W0 failure");
  EXPECT_EQ(getThreadLocalWasm("registration-owner"), newer->wasmHandle());
  EXPECT_EQ(registerThreadLocalWasmIfAbsent(original->wasmHandle()), nullptr);
  std::weak_ptr<WasmHandleBase> newer_vm = newer->wasmHandle();
  newer.reset();
  EXPECT_TRUE(newer_vm.expired());
  EXPECT_EQ(getThreadLocalWasm("registration-owner"), nullptr);
  EXPECT_EQ(registerThreadLocalWasmIfAbsent(original->wasmHandle()), nullptr);
  clearWasmCachesForTesting();
}

// Target-local rejection and traps preserve real failure state without poisoning the base.
TEST_P(TestVm, TargetGenerationFailureKeepsActualFailStateAndHealthyOldService) {
  struct FailureCase {
    bool start;
    bool configure;
    bool trap_start;
    bool trap_configure;
    FailState expected;
  };
  const FailureCase cases[] = {{true, false, false, false, FailState::StartFailed},
                               {false, true, false, false, FailState::ConfigureFailed},
                               {false, false, true, false, FailState::RuntimeError},
                               {false, false, false, true, FailState::RuntimeError}};
  for (const auto &test_case : cases) {
    clearWasmCachesForTesting();
    const auto state = std::make_shared<ControlledFailureState>();
    const auto new_vm = [this]() { return makeVm(engine_); };
    const auto clone = makeControlledCloneFactory(new_vm, state);
    const auto factory = makePluginHandleFactory();
    const auto plugin =
        std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "key");
    const auto changed =
        std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K1", false, "key");
    const auto base =
        createWasm("target-failure", readTestWasmFile("abi_export.wasm"), plugin,
                   makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
    auto old = getOrCreateThreadLocalPlugin(base, plugin, clone, factory);
    ASSERT_TRUE(old);
    old->wasm()->setShouldRebuild(true);
    std::shared_ptr<WasmHandleBase> target;
    ASSERT_TRUE(old->wasmHandle()->rebuild(target));
    ASSERT_TRUE(target);
    old->wasm()->setShouldRebuild(false);
    state->fail_start = test_case.start;
    state->fail_configure = test_case.configure;
    state->trap_start = test_case.trap_start;
    state->trap_configure = test_case.trap_configure;
    const auto result =
        getOrCreateThreadLocalPluginForWasmWithResult(base, changed, target, factory);
    EXPECT_EQ(result.handle, nullptr);
    EXPECT_EQ(result.fail_state, test_case.expected);
    EXPECT_EQ(target->wasm()->fail_state(), test_case.expected);
    EXPECT_FALSE(old->wasm()->isFailed());
    EXPECT_FALSE(base->wasm()->isFailed());
    EXPECT_EQ(
        getOrCreateThreadLocalPluginForWasmWithResult(base, changed, target, factory).fail_state,
        test_case.expected);
    EXPECT_EQ(getOrCreateThreadLocalPlugin(base, plugin, clone, factory), old);
  }
  clearWasmCachesForTesting();
}

// Invalid targets and factory results cannot publish an owner or redirect guest calls.
TEST_P(TestVm, TargetGenerationRejectsInvalidInputsBeforeGuestCalls) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  const auto clone = makeControlledCloneFactory(new_vm, state);
  const auto factory = makePluginHandleFactory();
  const auto plugin =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "key");
  const auto base =
      createWasm("target-inputs", readTestWasmFile("abi_export.wasm"), plugin,
                 makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
  auto owner = getOrCreateThreadLocalPlugin(base, plugin, clone, factory);
  ASSERT_TRUE(owner);
  const auto target = owner->wasmHandle();
  const auto starts = state->starts;
  EXPECT_EQ(getOrCreateThreadLocalPluginForWasmWithResult(nullptr, plugin, target, factory).handle,
            nullptr);
  EXPECT_EQ(getOrCreateThreadLocalPluginForWasmWithResult(base, nullptr, target, factory).handle,
            nullptr);
  EXPECT_EQ(getOrCreateThreadLocalPluginForWasmWithResult(base, plugin, nullptr, factory).handle,
            nullptr);
  EXPECT_EQ(getOrCreateThreadLocalPluginForWasmWithResult(base, plugin, base, factory).handle,
            nullptr);
  EXPECT_EQ(getOrCreateThreadLocalPluginForWasmWithResult(base, plugin, target, {}).handle,
            nullptr);
  const auto uninitialized = clone(base);
  EXPECT_EQ(
      getOrCreateThreadLocalPluginForWasmWithResult(base, plugin, uninitialized, factory).handle,
      nullptr);
  EXPECT_EQ(state->starts, starts);
  const auto other_base =
      createWasm("different-target-key", readTestWasmFile("abi_export.wasm"), plugin,
                 makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
  ASSERT_TRUE(other_base);
  auto other_target = clone(other_base);
  ASSERT_TRUE(other_target->wasm()->initialize());
  const auto calls_before_mismatch = state->starts;
  EXPECT_EQ(
      getOrCreateThreadLocalPluginForWasmWithResult(base, plugin, other_target, factory).handle,
      nullptr);
  EXPECT_EQ(state->starts, calls_before_mismatch);
  const auto changed =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K1", false, "key");
  const PluginHandleFactory no_handle = [](const std::shared_ptr<WasmHandleBase> &,
                                           const std::shared_ptr<PluginBase> &) {
    return std::shared_ptr<PluginHandleBase>{};
  };
  EXPECT_EQ(getOrCreateThreadLocalPluginForWasmWithResult(base, changed, target, no_handle).handle,
            nullptr);
  const PluginHandleFactory wrong_plugin = [&owner](const std::shared_ptr<WasmHandleBase> &,
                                                    const std::shared_ptr<PluginBase> &) {
    return owner;
  };
  EXPECT_EQ(
      getOrCreateThreadLocalPluginForWasmWithResult(base, changed, target, wrong_plugin).handle,
      nullptr);
  EXPECT_FALSE(target->wasm()->isFailed());
  EXPECT_EQ(getOrCreateThreadLocalPlugin(base, plugin, clone, factory), owner);
  base->wasm()->wasm_vm()->fail(FailState::RuntimeError, "real base failure");
  EXPECT_EQ(
      getOrCreateThreadLocalPluginForWasmWithResult(base, changed, target, factory).fail_state,
      FailState::RuntimeError);
  EXPECT_FALSE(target->wasm()->isFailed());
  clearWasmCachesForTesting();
}

// Expired metadata is pruned on access while remaining plugin and VM owners stay weak.
TEST_P(TestVm, GenerationPluginWeakIndexCleansConfigurationChurn) {
  clearWasmCachesForTesting();
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  const auto clone = makeControlledCloneFactory(new_vm, state);
  const auto factory = makePluginHandleFactory();
  const auto initial =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "initial", false, "key");
  const auto base =
      createWasm("weak-index-churn", readTestWasmFile("abi_export.wasm"), initial,
                 makeControlledWasmFactory(new_vm, state, "vm", "config"), clone, false);
  auto owner = getOrCreateThreadLocalPlugin(base, initial, clone, factory);
  ASSERT_TRUE(owner);
  auto target = owner->wasmHandle();
  for (size_t i = 0; i < 100; ++i) {
    const auto plugin = std::make_shared<PluginBase>("plugin", "root", "vm", engine_,
                                                     std::to_string(i), false, "key");
    auto created =
        getOrCreateThreadLocalPluginForWasmWithResult(base, plugin, target, factory).handle;
    ASSERT_TRUE(created);
    std::weak_ptr<PluginHandleBase> weak = created;
    created.reset();
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(target->getPlugin("weak-index-churn||" + plugin->key()), nullptr);
    EXPECT_EQ(target->pluginIndexSizeForTesting(), 1);
  }
  EXPECT_TRUE(staleLocalPluginsKeysForTesting().size() <= 1);
  std::weak_ptr<WasmHandleBase> weak_vm = target;
  owner.reset();
  target.reset();
  EXPECT_TRUE(weak_vm.expired());
  clearWasmCachesForTesting();
}

// Cache only successful complete keys on this base; a distinct configuration or base validates
// again.
TEST_P(TestVm, CanaryRecordsSuccessPerBaseAndCompletePluginKey) {
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  size_t clones = 0;
  const auto original_clone = makeControlledCloneFactory(new_vm, state);
  const WasmHandleCloneFactory clone = [&](const std::shared_ptr<WasmHandleBase> &base) {
    ++clones;
    return original_clone(base);
  };
  const auto plugin =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "host");
  auto wasm = std::make_shared<ControlledWasm>(new_vm(), "vm", "config", "canary-success", state);
  ASSERT_TRUE(wasm->load(readTestWasmFile("abi_export.wasm")));
  ASSERT_TRUE(wasm->initialize());
  const auto base = std::make_shared<ObservedCanaryHandle>(wasm);
  ASSERT_TRUE(base->canary(plugin, clone));
  EXPECT_EQ(clones, 1);
  const auto starts = state->starts;
  const auto configures = state->configures;
  EXPECT_TRUE(base->canary(plugin, clone));
  EXPECT_EQ(clones, 1);
  EXPECT_EQ(state->starts, starts);
  EXPECT_EQ(state->configures, configures);
  const auto changed =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K1", false, "host");
  ASSERT_NE(plugin->key(), changed->key());
  EXPECT_TRUE(base->canary(changed, clone));
  EXPECT_TRUE(base->canary(changed, clone));
  EXPECT_EQ(clones, 2);
  EXPECT_EQ(base->canaryBookkeeping().first, 2);

  auto other_wasm =
      std::make_shared<ControlledWasm>(new_vm(), "vm", "config", "canary-other-base", state);
  ASSERT_TRUE(other_wasm->load(readTestWasmFile("abi_export.wasm")));
  ASSERT_TRUE(other_wasm->initialize());
  const auto other_base = std::make_shared<ObservedCanaryHandle>(other_wasm);
  EXPECT_TRUE(other_base->canary(plugin, clone));
  EXPECT_EQ(clones, 3);
  EXPECT_EQ(other_base->canaryBookkeeping().first, 1);
}

// Start/configure/initialize failures do not become cached rejections; retry invokes validation.
TEST_P(TestVm, CanaryFailuresRemainRetryableAndDoNotPoisonBase) {
  for (size_t failure = 0; failure < 3; ++failure) {
    const auto state = std::make_shared<ControlledFailureState>();
    const auto new_vm = [this]() { return makeVm(engine_); };
    size_t clones = 0;
    const auto original_clone = makeControlledCloneFactory(new_vm, state);
    const WasmHandleCloneFactory clone = [&](const std::shared_ptr<WasmHandleBase> &base) {
      ++clones;
      return original_clone(base);
    };
    const auto plugin =
        std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "host");
    auto wasm = std::make_shared<ControlledWasm>(new_vm(), "vm", "config", "canary-retry", state);
    ASSERT_TRUE(wasm->load(readTestWasmFile("abi_export.wasm")));
    ASSERT_TRUE(wasm->initialize());
    const auto base = std::make_shared<ObservedCanaryHandle>(wasm);
    state->fail_start = failure == 0;
    state->fail_configure = failure == 1;
    state->clone_result =
        failure == 2 ? CloneResult::InitializeFailureWithoutState : CloneResult::Normal;
    EXPECT_FALSE(base->canary(plugin, clone));
    EXPECT_FALSE(base->canary(plugin, clone));
    EXPECT_EQ(clones, 2);
    EXPECT_EQ(base->canaryBookkeeping().first, 0);
    EXPECT_EQ(base->canaryBookkeeping().second, 0);
    EXPECT_FALSE(base->wasm()->isFailed());
    state->fail_start = false;
    state->fail_configure = false;
    state->clone_result = CloneResult::Normal;
    EXPECT_TRUE(base->canary(plugin, clone));
    EXPECT_EQ(clones, 3);
    EXPECT_TRUE(base->canary(plugin, clone));
    EXPECT_EQ(clones, 3);
  }
}

// Charge actual key length plus overhead: accept an exactly fitting entry, retry keys over the cap,
// and preserve existing skips after the budget fills. The budget is bookkeeping, not exact RSS.
TEST_P(TestVm, CanaryKeyByteBudgetPreservesValidationAtCapacity) {
  const size_t cap = 10 * 1024 * 1024;
  const size_t overhead = 64;
  const auto state = std::make_shared<ControlledFailureState>();
  const auto new_vm = [this]() { return makeVm(engine_); };
  size_t clones = 0;
  const auto original_clone = makeControlledCloneFactory(new_vm, state);
  const WasmHandleCloneFactory clone = [&](const std::shared_ptr<WasmHandleBase> &base) {
    ++clones;
    return original_clone(base);
  };
  auto wasm = std::make_shared<ControlledWasm>(new_vm(), "vm", "config", "canary-budget", state);
  ASSERT_TRUE(wasm->load(readTestWasmFile("abi_export.wasm")));
  ASSERT_TRUE(wasm->initialize());
  const auto base = std::make_shared<ObservedCanaryHandle>(wasm);
  const auto initial =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "host");
  ASSERT_EQ(initial->key().size(), 64);
  const size_t entry_cost = initial->key().size() + overhead;
  ASSERT_EQ(cap % entry_cost, 0);
  ASSERT_TRUE(base->canary(initial, clone));
  EXPECT_EQ(base->canaryBookkeeping().second, entry_cost);
  base->addSucceededKeyFixtures(cap / entry_cost - 2);
  ASSERT_EQ(base->canaryBookkeeping().second, cap - entry_cost);
  const auto exact =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K1", false, "host");
  EXPECT_TRUE(base->canary(exact, clone));
  EXPECT_EQ(base->canaryBookkeeping().first, cap / entry_cost);
  EXPECT_EQ(base->canaryBookkeeping().second, cap);
  EXPECT_TRUE(base->canary(exact, clone));
  EXPECT_EQ(clones, 2);
  const auto excluded =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K2", false, "host");
  EXPECT_TRUE(base->canary(excluded, clone));
  EXPECT_TRUE(base->canary(excluded, clone));
  EXPECT_EQ(clones, 4);
  EXPECT_TRUE(base->canary(initial, clone));
  EXPECT_EQ(clones, 4);
  EXPECT_EQ(base->canaryBookkeeping().first, cap / entry_cost);
  EXPECT_EQ(base->canaryBookkeeping().second, cap);
}

// Force concurrent misses before any insertion. All validations succeed, but the shared key is
// inserted/charged once; later reuse skips. No single-flight guarantee is implied.
TEST_P(TestVm, CanaryConcurrentMissesRecordAndChargeOneSuccess) {
  auto vm = makeVm(engine_);
  vm->integration() = std::make_unique<SilentCanaryIntegration>();
  auto wasm =
      std::make_shared<TestWasm>(std::move(vm), std::unordered_map<std::string, std::string>{},
                                 "vm", "config", "canary-concurrent");
  ASSERT_TRUE(wasm->load(readTestWasmFile("abi_export.wasm")));
  ASSERT_TRUE(wasm->initialize());
  const auto base = std::make_shared<ObservedCanaryHandle>(wasm);
  const auto plugin =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "host");
  const size_t thread_count = 8;
  std::mutex barrier_mutex;
  std::condition_variable barrier_cv;
  size_t arrivals = 0;
  std::atomic<size_t> clones{0};
  std::atomic<size_t> successes{0};
  const WasmHandleCloneFactory clone = [&](const std::shared_ptr<WasmHandleBase> &handle) {
    {
      std::unique_lock<std::mutex> lock(barrier_mutex);
      ++arrivals;
      barrier_cv.notify_all();
      barrier_cv.wait(lock, [&]() { return arrivals == thread_count; });
    }
    ++clones;
    auto local = std::make_shared<TestWasm>(handle, [this]() { return makeVm(engine_); });
    return std::make_shared<WasmHandleBase>(local);
  };
  std::vector<std::thread> threads;
  for (size_t i = 0; i < thread_count; ++i) {
    threads.emplace_back([&]() {
      if (base->canary(plugin, clone)) {
        ++successes;
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  EXPECT_EQ(successes.load(), thread_count);
  EXPECT_EQ(clones.load(), thread_count);
  EXPECT_EQ(base->canaryBookkeeping().first, 1);
  EXPECT_EQ(base->canaryBookkeeping().second, plugin->key().size() + 64);
  EXPECT_TRUE(base->canary(plugin, clone));
  EXPECT_EQ(clones.load(), thread_count);
}

// Absent VMs reject before cloning; clone failure keeps its original base failure attribution.
TEST_P(TestVm, CanaryInvalidVmAndCloneFailureKeepOriginalAttribution) {
  const auto plugin =
      std::make_shared<PluginBase>("plugin", "root", "vm", engine_, "K0", false, "host");
  size_t clones = 0;
  const WasmHandleCloneFactory clone = [&](const std::shared_ptr<WasmHandleBase> &) {
    ++clones;
    return std::shared_ptr<WasmHandleBase>{};
  };
  const auto killed = std::make_shared<WasmHandleBase>(nullptr);
  EXPECT_FALSE(killed->canary(plugin, clone));
  auto no_vm = std::make_shared<TestWasm>(std::unique_ptr<WasmVm>{});
  const auto invalid = std::make_shared<WasmHandleBase>(no_vm);
  EXPECT_FALSE(invalid->canary(plugin, clone));
  EXPECT_EQ(clones, 0);
  auto wasm = std::make_shared<TestWasm>(makeVm(engine_));
  const auto base = std::make_shared<ObservedCanaryHandle>(wasm);
  EXPECT_FALSE(base->canary(plugin, clone));
  EXPECT_EQ(clones, 1);
  EXPECT_EQ(base->wasm()->fail_state(), FailState::UnableToCloneVm);
  EXPECT_EQ(base->canaryBookkeeping().first, 0);
}

// Test each distinct plugin configuration when creating or reusing a base.
TEST_P(TestVm, AlwaysApplyCanary) {
  // Use different root_id, but the others are the same
  const auto *const plugin_name = "plugin_name";

  const std::string root_ids[2] = {"root_id_1", "root_id_2"};
  const std::string vm_ids[2] = {"vm_id_1", "vm_id_2"};
  const std::string vm_configs[2] = {"vm_config_1", "vm_config_2"};
  const std::string plugin_configs[3] = {"plugin_config_1", "plugin_config_2",
                                         /* raising the error */ ""};
  const std::string plugin_keys[2] = {"plugin_key_1", "plugin_key_2"};
  const auto fail_open = false;

  // Define common callbacks
  auto canary_count = 0;
  WasmHandleCloneFactory wasm_handle_clone_factory_for_canary =
      [&canary_count, this](const std::shared_ptr<WasmHandleBase> &base_wasm_handle)
      -> std::shared_ptr<WasmHandleBase> {
    auto wasm = std::make_shared<TestWasm>(
        base_wasm_handle, [this]() -> std::unique_ptr<WasmVm> { return makeVm(engine_); });
    canary_count++;
    return std::make_shared<WasmHandleBase>(wasm);
  };

  PluginHandleFactory plugin_handle_factory =
      [](const std::shared_ptr<WasmHandleBase> &base_wasm,
         const std::shared_ptr<PluginBase> &plugin) -> std::shared_ptr<PluginHandleBase> {
    return std::make_shared<PluginHandleBase>(base_wasm, plugin);
  };

  // Read the minimal loadable binary.
  auto source = readTestWasmFile("canary_check.wasm");

  WasmHandleFactory wasm_handle_factory_baseline =
      [this, vm_ids, vm_configs](std::string_view vm_key) -> std::shared_ptr<WasmHandleBase> {
    auto base_wasm =
        std::make_shared<TestWasm>(makeVm(engine_), std::unordered_map<std::string, std::string>(),
                                   vm_ids[0], vm_configs[0], vm_key);
    return std::make_shared<WasmHandleBase>(base_wasm);
  };

  // Create a baseline plugin.
  const auto plugin_baseline = std::make_shared<PluginBase>(
      plugin_name, root_ids[0], vm_ids[0], engine_, plugin_configs[0], fail_open, plugin_keys[0]);

  const auto vm_key_baseline = makeVmKey(vm_ids[0], vm_configs[0], "common_code");
  // Create a base Wasm by createWasm.
  auto wasm_handle_baseline =
      createWasm(vm_key_baseline, source, plugin_baseline, wasm_handle_factory_baseline,
                 wasm_handle_clone_factory_for_canary, false);
  ASSERT_TRUE(wasm_handle_baseline && wasm_handle_baseline->wasm());

  // Check if it ran for baseline root context
  EXPECT_TRUE(TestContext::isGlobalLogged("onConfigure: " + root_ids[0]));
  // For each create Wasm, canary should be done.
  EXPECT_EQ(canary_count, 1);

  bool first = true;
  std::unordered_set<std::shared_ptr<WasmHandleBase>> reference_holder;

  for (const auto &root_id : root_ids) {
    for (const auto &vm_id : vm_ids) {
      for (const auto &vm_config : vm_configs) {
        for (const auto &plugin_key : plugin_keys) {
          for (const auto &plugin_config : plugin_configs) {
            canary_count = 0;
            TestContext::resetGlobalLog();
            WasmHandleFactory wasm_handle_factory_comp =
                [this, vm_id,
                 vm_config](std::string_view vm_key) -> std::shared_ptr<WasmHandleBase> {
              auto base_wasm = std::make_shared<TestWasm>(
                  makeVm(engine_), std::unordered_map<std::string, std::string>(), vm_id, vm_config,
                  vm_key);
              return std::make_shared<WasmHandleBase>(base_wasm);
            };
            const auto plugin_comp = std::make_shared<PluginBase>(
                plugin_name, root_id, vm_id, engine_, plugin_config, fail_open, plugin_key);
            const auto vm_key = makeVmKey(vm_id, vm_config, "common_code");
            // Create a base Wasm by createWasm.
            auto wasm_handle_comp =
                createWasm(vm_key, source, plugin_comp, wasm_handle_factory_comp,
                           wasm_handle_clone_factory_for_canary, false);
            // Validate that canarying is cached for the first baseline plugin variant.
            if (first) {
              first = false;
              EXPECT_EQ(canary_count, 0);
            } else {
              // For each create Wasm, canary should be done.
              EXPECT_EQ(canary_count, 1);
              EXPECT_TRUE(TestContext::isGlobalLogged("onConfigure: " + root_id));
            }

            if (plugin_config.empty()) {
              // canary_check.wasm should raise the error at `onConfigure` in canary when the
              // `plugin_config` is empty string.
              EXPECT_EQ(wasm_handle_comp, nullptr);
              continue;
            }

            ASSERT_TRUE(wasm_handle_comp && wasm_handle_comp->wasm());
            // Keep the reference of wasm_handle_comp in order to utilize the WasmHandleBase
            // cache of createWasm. If we don't keep the reference, WasmHandleBase and VM will be
            // destroyed for each iteration.
            reference_holder.insert(wasm_handle_comp);

            // Wasm VM is unique for vm_key.
            if (vm_key == vm_key_baseline) {
              EXPECT_EQ(wasm_handle_baseline->wasm(), wasm_handle_comp->wasm());
            } else {
              EXPECT_NE(wasm_handle_baseline->wasm(), wasm_handle_comp->wasm());
            }

            // plugin->key() is unique for root_id + plugin_config + plugin_key.
            // plugin->key() is used as an identifier of local-specific plugins as well.
            if (root_id == root_ids[0] && plugin_config == plugin_configs[0] &&
                plugin_key == plugin_keys[0]) {
              EXPECT_EQ(plugin_baseline->key(), plugin_comp->key());
            } else {
              EXPECT_NE(plugin_baseline->key(), plugin_comp->key());
            }
          }
        }
      }
    }
  }
}

// Check that there are no stale thread-local cache keys (eventually)
TEST_P(TestVm, CleanupThreadLocalCacheKeys) {
  const auto *const plugin_name = "plugin_name";
  const auto *const root_id = "root_id";
  const auto *const vm_id = "vm_id";
  const auto *const vm_config = "vm_config";
  const auto *const plugin_config = "plugin_config";
  const auto fail_open = false;

  WasmHandleFactory wasm_handle_factory =
      [this, vm_id, vm_config](std::string_view vm_key) -> std::shared_ptr<WasmHandleBase> {
    auto base_wasm = std::make_shared<WasmBase>(makeVm(engine_), vm_id, vm_config, vm_key,
                                                std::unordered_map<std::string, std::string>{},
                                                AllowedCapabilitiesMap{});
    return std::make_shared<WasmHandleBase>(base_wasm);
  };

  WasmHandleCloneFactory wasm_handle_clone_factory =
      [this](const std::shared_ptr<WasmHandleBase> &base_wasm_handle)
      -> std::shared_ptr<WasmHandleBase> {
    auto wasm = std::make_shared<WasmBase>(
        base_wasm_handle, [this]() -> std::unique_ptr<WasmVm> { return makeVm(engine_); });
    return std::make_shared<WasmHandleBase>(wasm);
  };

  PluginHandleFactory plugin_handle_factory =
      [](const std::shared_ptr<WasmHandleBase> &base_wasm,
         const std::shared_ptr<PluginBase> &plugin) -> std::shared_ptr<PluginHandleBase> {
    return std::make_shared<PluginHandleBase>(base_wasm, plugin);
  };

  // Read the minimal loadable binary.
  auto source = readTestWasmFile("abi_export.wasm");

  // Simulate a plugin lifetime.
  const auto plugin1 = std::make_shared<PluginBase>(plugin_name, root_id, vm_id, engine_,
                                                    plugin_config, fail_open, "plugin_1");
  auto base_wasm_handle1 =
      createWasm("vm_1", source, plugin1, wasm_handle_factory, wasm_handle_clone_factory, false);
  ASSERT_TRUE(base_wasm_handle1 && base_wasm_handle1->wasm());

  auto local_plugin1 = getOrCreateThreadLocalPlugin(
      base_wasm_handle1, plugin1, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(local_plugin1 && local_plugin1->plugin());
  local_plugin1.reset();

  auto stale_plugins_keys = staleLocalPluginsKeysForTesting();
  EXPECT_EQ(1, stale_plugins_keys.size());

  // Now we create another plugin with a slightly different key and expect that there are no stale
  // thread-local cache entries.
  const auto plugin2 = std::make_shared<PluginBase>(plugin_name, root_id, vm_id, engine_,
                                                    plugin_config, fail_open, "plugin_2");
  auto local_plugin2 = getOrCreateThreadLocalPlugin(
      base_wasm_handle1, plugin2, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(local_plugin2 && local_plugin2->plugin());

  stale_plugins_keys = staleLocalPluginsKeysForTesting();
  EXPECT_TRUE(stale_plugins_keys.empty());

  // Trigger deletion of the thread-local WasmVM cloned from base_wasm_handle1 by freeing objects
  // referencing it.
  local_plugin2.reset();

  auto stale_wasms_keys = staleLocalWasmsKeysForTesting();
  EXPECT_EQ(1, stale_wasms_keys.size());

  // Create another base WASM handle and invoke WASM thread-local cache key cleanup.
  auto base_wasm_handle2 =
      createWasm("vm_2", source, plugin2, wasm_handle_factory, wasm_handle_clone_factory, false);
  ASSERT_TRUE(base_wasm_handle2 && base_wasm_handle2->wasm());

  auto local_plugin3 = getOrCreateThreadLocalPlugin(
      base_wasm_handle2, plugin2, wasm_handle_clone_factory, plugin_handle_factory);
  ASSERT_TRUE(local_plugin3 && local_plugin3->plugin());

  stale_wasms_keys = staleLocalWasmsKeysForTesting();
  EXPECT_TRUE(stale_wasms_keys.empty());
}

// Regression test for higress-group/higress#4034: doAfterVmCallActions() must not
// spin forever when a queued action re-enqueues itself during the drain. With the old
// unguarded `while (!empty())` loop this loops forever; with the drain-to-local fix each
// call runs the snapshot exactly once and the re-added copy is deferred to the next drain.
TEST_P(TestVm, DoAfterVmCallActionsReentrySafe) {
  // WasmBase::doAfterVmCallActions() calls shared_from_this(), so the instance must be
  // owned by a std::shared_ptr (a stack WasmBase would crash).
  auto wasm = std::make_shared<TestWasm>(makeVm(engine_));

  int count = 0;
  std::function<void()> f;
  f = [&]() {
    ++count;
    // Re-enqueue self during the drain. Under the old code this would be picked up by the
    // same loop and never terminate.
    wasm->addAfterVmCallAction(f);
  };

  wasm->addAfterVmCallAction(f);
  // Snapshot {f} runs exactly once; the re-added copy lands in the now-empty member queue.
  wasm->doAfterVmCallActions();
  EXPECT_EQ(count, 1); // Returns after one pass (the old while-loop would never return).

  // The re-added copy runs on the next frame (and re-enqueues once more).
  wasm->doAfterVmCallActions();
  EXPECT_EQ(count, 2);
}

// The older generation keeps receiving the notifications of the queue it registered, whichever
// generation enqueues. Registering the queue again from the same root adds none.
TEST_P(TestVm, SharedQueueNotifiesRegisteringGenerationAfterRebuild) {
  const ScopedWasmCacheCleanup cache_cleanup;
  QueueGenerations gens;
  ASSERT_NO_FATAL_FAILURE(buildQueueGenerations(engine_, &gens));

  ASSERT_EQ(gens.older_root->enqueueSharedQueue(gens.token, "from-older"), WasmResult::Ok);
  ASSERT_EQ(gens.newer_root->enqueueSharedQueue(gens.token, "from-newer"), WasmResult::Ok);
  EXPECT_EQ(gens.older_obs->deliveries, (QueueDeliveries{{gens.older->wasm().get(), gens.token},
                                                         {gens.older->wasm().get(), gens.token}}));
  EXPECT_TRUE(gens.newer_obs->deliveries.empty());

  SharedQueueDequeueToken again = 0;
  ASSERT_EQ(registerSharedQueueInCall(gens.older_root, gens.queue_name, &again), WasmResult::Ok);
  EXPECT_EQ(again, gens.token);
  EXPECT_EQ(gens.older_obs->posted, 2U);

  std::string item;
  EXPECT_EQ(gens.older_root->dequeueSharedQueue(gens.token, &item), WasmResult::Ok);
  EXPECT_EQ(item, "from-older");
  EXPECT_EQ(gens.older_root->dequeueSharedQueue(gens.token, &item), WasmResult::Ok);
  EXPECT_EQ(item, "from-newer");
}

// Once the registering generation is destroyed, nobody is notified, not even the newer root with
// the same context id. The item stays queued.
TEST_P(TestVm, SharedQueueDropsNotificationForReleasedGeneration) {
  const ScopedWasmCacheCleanup cache_cleanup;
  QueueGenerations gens;
  ASSERT_NO_FATAL_FAILURE(buildQueueGenerations(engine_, &gens));

  const std::weak_ptr<WasmBase> older_wasm = gens.older->wasm();
  gens.older.reset();
  ASSERT_TRUE(older_wasm.expired());

  ASSERT_EQ(gens.newer_root->enqueueSharedQueue(gens.token, "late"), WasmResult::Ok);
  EXPECT_TRUE(gens.newer_obs->deliveries.empty());
  EXPECT_EQ(gens.older_obs->posted, 0U);
  std::string item;
  EXPECT_EQ(gens.newer_root->dequeueSharedQueue(gens.token, &item), WasmResult::Ok);
  EXPECT_EQ(item, "late");
}

// A newer generation that registers a non-empty queue is notified through its own call_on_thread
// once per item. What is still pending for the destroyed older generation reaches nobody.
TEST_P(TestVm, SharedQueueNotifiesNewOwnerOfNonEmptyQueue) {
  const ScopedWasmCacheCleanup cache_cleanup;
  QueueGenerations gens;
  ASSERT_NO_FATAL_FAILURE(buildQueueGenerations(engine_, &gens));
  gens.older_obs->defer = true;
  gens.newer_obs->defer = true;
  gens.newer_obs->dequeue_one = true;

  ASSERT_EQ(gens.older_root->enqueueSharedQueue(gens.token, "first"), WasmResult::Ok);
  ASSERT_EQ(gens.older_root->enqueueSharedQueue(gens.token, "second"), WasmResult::Ok);
  const std::weak_ptr<WasmBase> older_wasm = gens.older->wasm();
  gens.older.reset();
  ASSERT_TRUE(older_wasm.expired());

  SharedQueueDequeueToken newer_token = 0;
  ASSERT_EQ(registerSharedQueueInCall(gens.newer_root, gens.queue_name, &newer_token),
            WasmResult::Ok);
  ASSERT_EQ(newer_token, gens.token);
  EXPECT_EQ(gens.older_obs->pending.size(), 2U);
  EXPECT_EQ(gens.newer_obs->pending.size(), 2U);

  gens.older_obs->drain();
  EXPECT_TRUE(gens.older_obs->deliveries.empty());
  EXPECT_TRUE(gens.newer_obs->deliveries.empty());
  gens.newer_obs->drain();
  EXPECT_EQ(gens.newer_obs->deliveries, (QueueDeliveries{{gens.newer->wasm().get(), gens.token},
                                                         {gens.newer->wasm().get(), gens.token}}));
  EXPECT_EQ(gens.newer_obs->dequeued, (std::vector<std::string>{"first", "second"}));
}

// While both generations are alive, each is notified of the item that was queued before the
// handover. The item enqueued after it is announced to the newer generation only.
TEST_P(TestVm, SharedQueueHandoverWhileOlderOwnerAlive) {
  const ScopedWasmCacheCleanup cache_cleanup;
  QueueGenerations gens;
  ASSERT_NO_FATAL_FAILURE(buildQueueGenerations(engine_, &gens));
  gens.older_obs->defer = true;
  gens.newer_obs->defer = true;

  ASSERT_EQ(gens.older_root->enqueueSharedQueue(gens.token, "before"), WasmResult::Ok);
  SharedQueueDequeueToken newer_token = 0;
  ASSERT_EQ(registerSharedQueueInCall(gens.newer_root, gens.queue_name, &newer_token),
            WasmResult::Ok);
  ASSERT_EQ(newer_token, gens.token);
  ASSERT_EQ(gens.older_root->enqueueSharedQueue(gens.token, "after"), WasmResult::Ok);
  EXPECT_EQ(gens.older_obs->pending.size(), 1U);
  EXPECT_EQ(gens.newer_obs->pending.size(), 2U);

  gens.older_obs->drain();
  gens.newer_obs->drain();
  EXPECT_EQ(gens.older_obs->deliveries, (QueueDeliveries{{gens.older->wasm().get(), gens.token}}));
  EXPECT_EQ(gens.newer_obs->deliveries, (QueueDeliveries{{gens.newer->wasm().get(), gens.token},
                                                         {gens.newer->wasm().get(), gens.token}}));
}

// Takeover and enqueue notifications that call_on_thread runs inline during a guest call reach
// onQueueReady only after the call has returned, so they cannot clear its stopNextIteration().
TEST(SharedQueueOwnership, TakeoverNotificationDefersUntilCallExit) {
  const std::string_view vm_id = "shared-queue-defer-vm-id";
  const auto wasm = std::make_shared<QueueRecordingWasm>(nullptr, vm_id);
  const auto &observations = wasm->observations;
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", vm_id, "",
                                                   "plugin_config", false, "plugin_key");
  QueueRecordingContext first(wasm.get(), plugin, observations);
  QueueRecordingContext second(wasm.get(), plugin, observations);
  SharedQueueDequeueToken token = 0;
  ASSERT_EQ(registerSharedQueueInCall(&first, "name", &token), WasmResult::Ok);
  ASSERT_EQ(first.enqueueSharedQueue(token, "before"), WasmResult::Ok);
  ASSERT_EQ(observations->roots, (std::vector<uint32_t>{first.id()}));

  SharedQueueDequeueToken second_token = 0;
  {
    const DeferAfterCallActions actions(&second);
    const SaveRestoreContext saved_context(&second);
    wasm->stopNextIteration(true);
    EXPECT_EQ(second.registerSharedQueue("name", &second_token), WasmResult::Ok);
    EXPECT_EQ(second.enqueueSharedQueue(token, "during"), WasmResult::Ok);
    EXPECT_EQ(observations->posted, 3U);
    EXPECT_EQ(observations->roots, (std::vector<uint32_t>{first.id()}));
    EXPECT_TRUE(wasm->isNextIterationStopped());
  }
  EXPECT_EQ(second_token, token);
  EXPECT_EQ(observations->roots, (std::vector<uint32_t>{first.id(), second.id(), second.id()}));

  // Registering the queue again from the same root posts nothing.
  ASSERT_EQ(registerSharedQueueInCall(&second, "name", &second_token), WasmResult::Ok);
  EXPECT_EQ(observations->posted, 3U);

  // A VM that no shared_ptr owns can take a queue over, but its notifications are dropped.
  QueueRecordingWasm stack_wasm(nullptr, vm_id);
  QueueRecordingContext stack_root(&stack_wasm, plugin, stack_wasm.observations);
  EXPECT_EQ(registerSharedQueueInCall(&stack_root, "name", &second_token), WasmResult::Ok);
  EXPECT_EQ(stack_wasm.observations->posted, 2U);
  EXPECT_TRUE(stack_wasm.observations->deliveries.empty());
}

// ~WasmBase() frees the VM's storage at once, however many queues it owns. Those queues keep their
// items and notify nobody, and a queue it handed over keeps notifying the new owner.
TEST(SharedQueueOwnership, DestructionReleasesRegistrantAndPreservesTakeover) {
  const std::string_view vm_id = "shared-queue-release-vm-id";
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", vm_id, "",
                                                   "plugin_config", false, "plugin_key");
  const auto live = std::make_shared<size_t>(0);
  auto old_wasm = std::allocate_shared<QueueRecordingWasm>(
      CountingAllocator<QueueRecordingWasm>(live), nullptr, vm_id);
  const auto old_observations = old_wasm->observations;
  const auto new_wasm = std::make_shared<QueueRecordingWasm>(nullptr, vm_id);
  QueueRecordingContext new_root(new_wasm.get(), plugin, new_wasm->observations);
  SharedQueueDequeueToken first = 0;
  SharedQueueDequeueToken second = 0;
  SharedQueueDequeueToken handed_over = 0;
  {
    QueueRecordingContext old_root(old_wasm.get(), plugin, old_observations);
    ASSERT_EQ(registerSharedQueueInCall(&old_root, "first", &first), WasmResult::Ok);
    ASSERT_EQ(registerSharedQueueInCall(&old_root, "second", &second), WasmResult::Ok);
    ASSERT_EQ(registerSharedQueueInCall(&old_root, "handed-over", &handed_over), WasmResult::Ok);
    ASSERT_EQ(old_root.enqueueSharedQueue(first, "queued"), WasmResult::Ok);
    ASSERT_EQ(old_root.enqueueSharedQueue(second, "queued"), WasmResult::Ok);
  }
  SharedQueueDequeueToken new_token = 0;
  ASSERT_EQ(registerSharedQueueInCall(&new_root, "handed-over", &new_token), WasmResult::Ok);
  ASSERT_EQ(new_token, handed_over);
  ASSERT_EQ(old_observations->posted, 2U);
  ASSERT_EQ(*live, 1U);

  old_wasm.reset();
  EXPECT_EQ(*live, 0U);

  for (const auto token : {first, second}) {
    std::string item;
    ASSERT_EQ(new_root.enqueueSharedQueue(token, "later"), WasmResult::Ok);
    EXPECT_EQ(new_root.dequeueSharedQueue(token, &item), WasmResult::Ok);
    EXPECT_EQ(item, "queued");
  }
  EXPECT_EQ(old_observations->posted, 2U);
  ASSERT_EQ(new_root.enqueueSharedQueue(handed_over, "item"), WasmResult::Ok);
  EXPECT_EQ(new_wasm->observations->deliveries, (QueueDeliveries{{new_wasm.get(), handed_over}}));
}

// A guest that passes an invalid token_ptr gets an error and does not take the queue over.
TEST_P(TestVm, SharedQueueRegisterInvalidTokenPointerLeavesOwnerUntouched) {
  const std::string_view vm_id = "shared-queue-token-ptr-vm-id";
  const auto wasm = std::make_shared<QueueRecordingWasm>(makeVm(engine_), vm_id);
  ASSERT_TRUE(wasm->load(readTestWasmFile("abi_export.wasm"), false));
  ASSERT_TRUE(wasm->initialize());
  const auto plugin = std::make_shared<PluginBase>("plugin_name", "root_id", vm_id, engine_,
                                                   "plugin_config", false, "plugin_key");
  QueueRecordingContext owner(wasm.get(), plugin, wasm->observations);
  QueueRecordingContext other(wasm.get(), plugin, wasm->observations);
  const std::string_view queue_name = "name";
  SharedQueueDequeueToken token = 0;
  ASSERT_EQ(registerSharedQueueInCall(&owner, queue_name, &token), WasmResult::Ok);
  ASSERT_EQ(owner.enqueueSharedQueue(token, "before"), WasmResult::Ok);

  const uint64_t name_ptr = wasm->copyString(queue_name);
  ASSERT_NE(name_ptr, 0U);
  {
    const DeferAfterCallActions actions(&other);
    const SaveRestoreContext saved_context(&other);
    const Word result =
        exports::register_shared_queue(Word(name_ptr), Word(queue_name.size()), Word(UINT32_MAX));
    EXPECT_EQ(static_cast<WasmResult>(result.u64_), WasmResult::InvalidMemoryAccess);
  }
  ASSERT_EQ(owner.enqueueSharedQueue(token, "after"), WasmResult::Ok);
  EXPECT_EQ(wasm->observations->roots, (std::vector<uint32_t>{owner.id(), owner.id()}));
}

#if defined(PROXY_WASM_HOST_ENGINE_NULL)
namespace {

struct NullQueueState {
  // Posted notifications and what the roots below did, in order.
  std::vector<std::string> events;
  // A queue that the root "owner" registered.
  SharedQueueDequeueToken owner_token = 0;
};

NullQueueState g_null_queue_state;

void registerNullQueue(std::string_view name) {
  SharedQueueDequeueToken token = 0;
  EXPECT_EQ(null_plugin::proxy_register_shared_queue(name.data(), name.size(), &token),
            WasmResult::Ok);
}

class NullQueueRoot : public null_plugin::RootContext {
public:
  using null_plugin::RootContext::RootContext;

  void onQueueReady(uint32_t /*token*/) override {
    g_null_queue_state.events.push_back(std::string(root_id()) + " ready");
  }
};

// Takes a queue over and enqueues to the queue of another root while it is being constructed.
class NullConstructorRoot : public NullQueueRoot {
public:
  NullConstructorRoot(uint32_t id, std::string_view root_id) : NullQueueRoot(id, root_id) {
    registerNullQueue("backlog");
    const std::string_view item = "item";
    EXPECT_EQ(null_plugin::proxy_enqueue_shared_queue(g_null_queue_state.owner_token, item.data(),
                                                      item.size()),
              WasmResult::Ok);
    g_null_queue_state.events.emplace_back("constructed");
  }
};

// Takes a queue over while it is being deleted.
class NullDeleteRoot : public NullQueueRoot {
public:
  using NullQueueRoot::NullQueueRoot;

  void onDelete() override {
    registerNullQueue("backlog");
    g_null_queue_state.events.emplace_back("deleted");
  }
};

template <typename Root>
std::unique_ptr<null_plugin::RootContext> makeNullRoot(uint32_t id, std::string_view root_id) {
  return std::make_unique<Root>(id, root_id);
}

RegisterNullVmPluginFactory register_null_queue_test_plugin("null_shared_queue_test_plugin", []() {
  static NullPluginRegistry registry;
  registry.root_factories["owner"] = makeNullRoot<NullQueueRoot>;
  registry.root_factories["constructor"] = makeNullRoot<NullConstructorRoot>;
  registry.root_factories["delete"] = makeNullRoot<NullDeleteRoot>;
  return std::make_unique<NullPlugin>(&registry);
});

class NullQueueContext : public TestContext {
public:
  using TestContext::TestContext;

  // NullPlugin passes the path with its terminating NUL.
  WasmResult getProperty(std::string_view path, std::string *result) override {
    return TestContext::getProperty(path.substr(0, path.find('\0')), result);
  }
};

class NullQueueWasm : public TestWasm {
public:
  using TestWasm::TestWasm;

  ContextBase *createRootContext(const std::shared_ptr<PluginBase> &plugin) override {
    return new NullQueueContext(this, plugin);
  }

  CallOnThreadFunction callOnThreadFunction() override {
    return [](const std::function<void()> &f) {
      g_null_queue_state.events.emplace_back("posted");
      f();
    };
  }
};

} // namespace

// NullPlugin roots that take a queue over from their constructor and from onDelete(). Notifications
// posted during construction arrive once the root exists. A deleted root is not notified.
TEST(SharedQueueOwnership, NullPluginTakeoverLifecycle) {
  const std::string_view vm_id = "shared-queue-null-vm-id";
  auto vm = createNullVm();
  vm->integration() = std::make_unique<TestIntegration>();
  const auto wasm = std::make_shared<NullQueueWasm>(
      std::move(vm), std::unordered_map<std::string, std::string>{}, vm_id);
  ASSERT_TRUE(wasm->load("null_shared_queue_test_plugin", false));
  ASSERT_TRUE(wasm->initialize());
  const auto start_root = [&wasm, vm_id](std::string_view root_id) {
    return wasm->start(std::make_shared<PluginBase>("plugin_name", root_id, vm_id, "null",
                                                    "plugin_config", false, "plugin_key"));
  };

  g_null_queue_state = {};
  auto &events = g_null_queue_state.events;
  auto *owner = start_root("owner");
  ASSERT_NE(owner, nullptr);
  ASSERT_EQ(registerSharedQueueInCall(owner, "owner", &g_null_queue_state.owner_token),
            WasmResult::Ok);
  SharedQueueDequeueToken backlog = 0;
  ASSERT_EQ(registerSharedQueueInCall(owner, "backlog", &backlog), WasmResult::Ok);
  ASSERT_EQ(owner->enqueueSharedQueue(backlog, "item"), WasmResult::Ok);

  events.clear();
  ASSERT_NE(start_root("constructor"), nullptr);
  EXPECT_EQ(events, (std::vector<std::string>{"posted", "posted", "constructed",
                                              "constructor ready", "owner ready"}));

  auto *deleted = start_root("delete");
  ASSERT_NE(deleted, nullptr);
  events.clear();
  deleted->onDelete();
  EXPECT_EQ(events, (std::vector<std::string>{"posted", "deleted"}));
}
#endif

} // namespace proxy_wasm
