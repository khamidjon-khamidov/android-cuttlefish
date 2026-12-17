/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <grpcpp/server_context.h>
#include <grpcpp/support/status.h>
#include <grpcpp/support/sync_stream.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol.grpc.pb.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol.pb.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol_wire.pb.h"

namespace cuttlefish {

struct SubscriberQueue {
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<caraudiocontrol::FocusChange> pending;
  bool closed = false;
  std::string close_reason;
};

enum class TransactionOutcome {
  Replied,
  Disconnected,
  TimedOut,
  Cancelled,
  InvalidPayload,
};

struct TransactionResult {
  TransactionOutcome outcome = TransactionOutcome::Disconnected;
  caraudiocontrol::wire::HalMessage reply;
};

class GuestLink {
 public:
  explicit GuestLink(SharedFD server_fd,
                     std::optional<uint32_t> expected_guest_cid = std::nullopt);
  ~GuestLink();

  void Start();
  void Stop();
  bool Connected() const { return connected_.load(); }

  TransactionResult Transact(caraudiocontrol::wire::ControllerMessage message,
                             std::chrono::milliseconds timeout,
                             const grpc::ServerContext* context = nullptr);
  int Subscribe(std::shared_ptr<SubscriberQueue> queue);
  void Unsubscribe(int id);
  bool WaitForSubscribers(size_t min_count, std::chrono::milliseconds timeout);

 private:
  struct PendingWaiter {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool disconnected = false;
    caraudiocontrol::wire::HalMessage reply;
  };

  void ServerLoop();
  void AcceptGuestConnection();
  void DisconnectActiveGuest();
  bool ReadAndDispatch(const SharedFD& fd);
  void Dispatch(const caraudiocontrol::wire::HalMessage& message);
  void ResolveWaiter(uint64_t request_id,
                     const caraudiocontrol::wire::HalMessage& reply);
  void RemoveWaiter(uint64_t request_id);
  void FailAllWaiters();
  std::vector<std::shared_ptr<SubscriberQueue>> SnapshotSubscribers();
  void Broadcast(const caraudiocontrol::FocusChange& change);
  void DisconnectSubscribers(const std::string& reason);
  void CloseAllSubscribers();

  SharedFD server_fd_;
  const std::optional<uint32_t> expected_guest_cid_;
  SharedFD stop_event_fd_;
  std::atomic<bool> running_{false};
  std::atomic<bool> connected_{false};
  std::atomic<uint64_t> next_request_id_{1};
  std::thread thread_;

  std::mutex write_mutex_;
  std::mutex fd_mutex_;
  SharedFD fd_;

  std::mutex waiters_mutex_;
  std::map<uint64_t, std::shared_ptr<PendingWaiter>> waiters_;

  std::mutex subscribers_mutex_;
  std::condition_variable subscribers_cv_;
  bool subscribers_closed_ = false;
  int next_subscriber_id_ = 0;
  std::map<int, std::shared_ptr<SubscriberQueue>> subscribers_;
};

class CarAudioControlServiceImpl final
    : public caraudiocontrol::CarAudioControlService::Service {
 public:
  explicit CarAudioControlServiceImpl(
      GuestLink& link, std::chrono::milliseconds default_timeout =
                           std::chrono::milliseconds(5000));

  grpc::Status RequestFocus(grpc::ServerContext* context,
                            const caraudiocontrol::RequestFocusRequest* request,
                            caraudiocontrol::FocusResponse* response) override;
  grpc::Status AbandonFocus(grpc::ServerContext* context,
                            const caraudiocontrol::AbandonFocusRequest* request,
                            caraudiocontrol::FocusResponse* response) override;
  grpc::Status GetState(grpc::ServerContext* context,
                        const caraudiocontrol::GetStateRequest* request,
                        caraudiocontrol::AudioControlState* state) override;
  grpc::Status StreamFocusChanges(
      grpc::ServerContext* context,
      const caraudiocontrol::StreamFocusChangesRequest* request,
      grpc::ServerWriter<caraudiocontrol::FocusChange>* writer) override;
  grpc::Status SendGainCallback(
      grpc::ServerContext* context,
      const caraudiocontrol::GainCallbackRequest* request,
      caraudiocontrol::CallbackResponse* response) override;
  grpc::Status SendPortsCallback(
      grpc::ServerContext* context,
      const caraudiocontrol::PortsCallbackRequest* request,
      caraudiocontrol::CallbackResponse* response) override;

 private:
  std::chrono::milliseconds Timeout(const grpc::ServerContext* context,
                                    int32_t timeout_ms) const;

  GuestLink& link_;
  const std::chrono::milliseconds default_timeout_;
};

}  // namespace cuttlefish
