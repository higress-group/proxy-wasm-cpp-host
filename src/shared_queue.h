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

#pragma once

#include <memory>
#include <mutex>

#include "include/proxy-wasm/wasm.h"

namespace proxy_wasm {

class SharedQueue {
public:
  SharedQueue(bool register_vm_id_callback = true);

  // Makes root context `context_id` of `wasm` the receiver of the queue's onQueueReady
  // notifications and returns the queue token. `call_on_thread` runs the notifications on the
  // thread that owns `wasm`; the first one passed for a VM serves all queues of that VM. A new
  // receiver is notified once per item already queued.
  uint32_t registerQueue(std::string_view vm_id, std::string_view queue_name, uint32_t context_id,
                         CallOnThreadFunction call_on_thread, WasmBase &wasm);
  uint32_t resolveQueue(std::string_view vm_id, std::string_view queue_name);
  WasmResult dequeue(uint32_t token, std::string *data);
  WasmResult enqueue(uint32_t token, std::string_view value);

  // Drops the callback and the weak reference held for `wasm`. The queues it registered keep their
  // items.
  void releaseRegistrant(const WasmBase *wasm);
  void deleteByVmId(std::string_view vm_id);
  uint32_t nextQueueToken();

private:
  // A VM that registered queues. Several generations of one vm_key can be alive on a thread, so
  // the VM is held by instance, not looked up by key.
  struct Registrant {
    std::weak_ptr<WasmBase> wasm;
    CallOnThreadFunction call_on_thread;
  };

  struct Queue {
    std::weak_ptr<const Registrant> registrant;
    uint32_t context_id = 0;
    std::deque<std::string> queue;
  };

  // TODO: use std::shared_mutex in C++17.
  std::mutex mutex_;
  uint32_t next_queue_token_ = 1;

  struct pair_hash {
    template <class T1, class T2> std::size_t operator()(const std::pair<T1, T2> &pair) const {
      return std::hash<T1>()(pair.first) ^ std::hash<T2>()(pair.second);
    }
  };

  using QueueKeySet = std::unordered_set<std::pair<std::string, std::string>, pair_hash>;

  // vm_id -> queue keys
  std::unordered_map<std::string, QueueKeySet> vm_queue_keys_;
  // queue key -> token
  std::unordered_map<std::pair<std::string, std::string>, uint32_t, pair_hash> queue_tokens_;
  // token -> queue
  std::unordered_map<uint32_t, Queue> queues_;
  // VM -> the registrant shared by all queues of that VM. Queues only hold it weakly, so removing
  // an entry drops the callback and the reference to the VM while the queues live on.
  std::unordered_map<const WasmBase *, std::shared_ptr<const Registrant>> registrants_;
};

SharedQueue &getGlobalSharedQueue();

} // namespace proxy_wasm
