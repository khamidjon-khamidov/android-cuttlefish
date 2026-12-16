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

#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol_proxy.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <grpcpp/server_context.h>
#include <grpcpp/support/status.h>
#include <grpcpp/support/status_code_enum.h>
#include <grpcpp/support/sync_stream.h>
#ifdef __linux__
#include <linux/vm_sockets.h>  // IWYU pragma: keep: AF_VSOCK, sockaddr_vm
#endif
#include <sys/eventfd.h>  // IWYU pragma: keep: EFD_CLOEXEC, EFD_NONBLOCK
#include <sys/poll.h>  // IWYU pragma: keep: POLLERR, POLLHUP, POLLIN, POLLNVAL
#include <sys/socket.h>  // IWYU pragma: keep: MSG_NOSIGNAL, SHUT_RDWR, SOL_SOCKET, SO_RCVTIMEO, SO_SNDTIMEO, getpeername, sockaddr, socklen_t
#include <sys/time.h>    // IWYU pragma: keep: timeval
#include <sys/types.h>   // IWYU pragma: keep: ssize_t
#include <unistd.h>      // IWYU pragma: keep: close

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/log/log.h"

#include "cuttlefish/common/libs/fs/fd.h"
#include "cuttlefish/common/libs/fs/shared_buf.h"
#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol.pb.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol_wire.pb.h"
#include "cuttlefish/result/result_type.h"

namespace cuttlefish {
namespace {

using caraudiocontrol::AbandonFocusRequest;
using caraudiocontrol::AudioContentType;
using caraudiocontrol::AudioControlState;
using caraudiocontrol::AudioFocusChange;
using caraudiocontrol::AudioUsage;
using caraudiocontrol::CallbackResponse;
using caraudiocontrol::FocusChange;
using caraudiocontrol::FocusIdentity;
using caraudiocontrol::FocusResponse;
using caraudiocontrol::GainCallbackRequest;
using caraudiocontrol::GetStateRequest;
using caraudiocontrol::PortsCallbackRequest;
using caraudiocontrol::RequestFocusRequest;
using caraudiocontrol::StreamFocusChangesRequest;
using caraudiocontrol::wire::ControllerMessage;
using caraudiocontrol::wire::HalMessage;

constexpr uint32_t kMaxMessageBytes = 64 * 1024;
constexpr size_t kMaxSubscriberQueueSize = 256;
constexpr auto kStreamCancelPollInterval = std::chrono::milliseconds(100);
constexpr auto kMaxRpcTimeout = std::chrono::seconds(60);
constexpr time_t kSocketIoTimeoutSec = 2;

void FillApiIdentity(const caraudiocontrol::wire::FocusIdentity& wire_id,
                     FocusIdentity* out) {
  out->set_zone_id(wire_id.zone_id());
  out->set_usage(static_cast<AudioUsage>(wire_id.usage()));
  out->set_content_type(static_cast<AudioContentType>(wire_id.content_type()));
  out->set_tags(wire_id.tags());
}

void FillWireIdentity(const FocusIdentity& api_id,
                      caraudiocontrol::wire::FocusIdentity* out) {
  out->set_zone_id(api_id.zone_id());
  out->set_usage(static_cast<int32_t>(api_id.usage()));
  out->set_content_type(static_cast<int32_t>(api_id.content_type()));
  out->set_tags(api_id.tags());
}

bool SendFramedBytes(const SharedFD& fd, const void* data, size_t size) {
  const auto* cursor = static_cast<const char*>(data);
  while (size > 0) {
    const ssize_t written = fd->Send(cursor, size, MSG_NOSIGNAL);
    if (written <= 0) {
      return false;
    }
    cursor += written;
    size -= static_cast<size_t>(written);
  }
  return true;
}

template <typename RespT>
bool PopulateCommonFailure(const TransactionResult& result,
                           const char* timeout_reason, RespT* response) {
  if (result.outcome == TransactionOutcome::InvalidPayload) {
    response->set_status(RespT::REJECTED);
    response->set_reason("request exceeds 64 KiB vsock frame limit");
    return true;
  }
  if (result.outcome == TransactionOutcome::Disconnected) {
    response->set_status(RespT::UNAVAILABLE);
    response->set_reason("guest AudioControl HAL is not connected");
    return true;
  }
  if (result.outcome == TransactionOutcome::TimedOut) {
    response->set_status(RespT::TIMEOUT);
    response->set_reason(timeout_reason);
    return true;
  }
  if (result.reply.has_error()) {
    response->set_status(RespT::REJECTED);
    response->set_reason(result.reply.error().reason());
    return true;
  }
  return false;
}

void PopulateFocusResponse(const TransactionResult& result,
                           FocusResponse* response) {
  if (PopulateCommonFailure(
          result, "timed out waiting for guest focus response", response)) {
    return;
  }
  if (!result.reply.has_focus_change()) {
    response->set_status(FocusResponse::REJECTED);
    response->set_reason("unexpected guest focus reply");
    return;
  }
  const auto change =
      static_cast<AudioFocusChange>(result.reply.focus_change().focus_change());
  if (change == caraudiocontrol::FOCUS_NONE) {
    response->set_status(FocusResponse::REJECTED);
    response->set_reason("unexpected guest focus reply");
    return;
  }
  response->set_focus_change(change);
  response->set_status(change > 0 ? FocusResponse::GRANTED
                                  : FocusResponse::LOSS);
}

void PopulateCallbackResponse(const TransactionResult& result,
                              CallbackResponse* response) {
  if (PopulateCommonFailure(result, "timed out waiting for guest callback ack",
                            response)) {
    return;
  }
  if (!result.reply.has_ack()) {
    response->set_status(CallbackResponse::REJECTED);
    response->set_reason("unexpected guest callback reply");
    return;
  }
  response->set_status(CallbackResponse::OK);
}

class SubscriptionGuard {
 public:
  SubscriptionGuard(GuestLink& link, std::shared_ptr<SubscriberQueue> queue)
      : link_(link), id_(link.Subscribe(std::move(queue))) {}
  ~SubscriptionGuard() { link_.Unsubscribe(id_); }

 private:
  GuestLink& link_;
  const int id_;
};

bool IsExpectedVsockPeer(const SharedFD& fd, uint32_t expected_cid) {
#ifdef __linux__
  const int raw_fd = fd->UNMANAGED_Dup();
  if (raw_fd < 0) {
    return false;
  }
  sockaddr_vm peer{};
  socklen_t peer_len = sizeof(peer);
  const int rc =
      getpeername(raw_fd, reinterpret_cast<sockaddr*>(&peer), &peer_len);
  const int err = errno;
  close(raw_fd);
  if (rc != 0) {
    LOG(WARNING) << "Failed to query AudioControl peer address: errno=" << err;
    return false;
  }
  if (peer.svm_family != AF_VSOCK || peer.svm_cid != expected_cid) {
    LOG(WARNING) << "Rejecting unexpected AudioControl peer (family="
                 << peer.svm_family << ", cid=" << peer.svm_cid
                 << ", expected_cid=" << expected_cid << ")";
    return false;
  }
  return true;
#else
  (void)fd;
  (void)expected_cid;
  return true;
#endif
}

}  // namespace

GuestLink::GuestLink(SharedFD server_fd,
                     std::optional<uint32_t> expected_guest_cid)
    : server_fd_(std::move(server_fd)),
      expected_guest_cid_(expected_guest_cid) {}

GuestLink::~GuestLink() { Stop(); }

void GuestLink::Start() {
  if (!server_fd_->IsOpen()) {
    LOG(ERROR) << "Cannot start GuestLink without an open server_fd";
    return;
  }
  const int server_flags = server_fd_->Fcntl(F_GETFL, 0);
  if (server_flags >= 0) {
    server_fd_->Fcntl(F_SETFL, server_flags | O_NONBLOCK);
  }
  if (running_.exchange(true)) {
    return;
  }
  Result<Fd, int> event_res = Fd::Event(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (!event_res.has_value()) {
    LOG(ERROR) << "Failed to create stop eventfd for GuestLink: "
               << event_res.error();
    running_ = false;
    return;
  }
  stop_event_fd_ = SharedFD(std::move(*event_res));
  thread_ = std::thread([this] { ServerLoop(); });
}

void GuestLink::Stop() {
  if (!running_.exchange(false)) {
    return;
  }
  if (stop_event_fd_->IsOpen() && stop_event_fd_->EventfdWrite(1) != 0) {
    LOG(WARNING) << "Failed to signal stop eventfd for GuestLink: "
                 << stop_event_fd_->StrError();
  }
  SharedFD active_fd;
  {
    std::lock_guard<std::mutex> lock(fd_mutex_);
    active_fd = fd_;
  }
  if (active_fd->IsOpen()) {
    active_fd->Shutdown(SHUT_RDWR);
  }
  FailAllWaiters();
  CloseAllSubscribers();
  if (thread_.joinable()) {
    thread_.join();
  }
  stop_event_fd_ = SharedFD();
}

TransactionResult GuestLink::Transact(ControllerMessage message,
                                      std::chrono::milliseconds timeout,
                                      const grpc::ServerContext* context) {
  if (context != nullptr && context->IsCancelled()) {
    return {.outcome = TransactionOutcome::Cancelled};
  }
  const uint64_t request_id = next_request_id_.fetch_add(1);
  message.set_request_id(request_id);

  std::string payload;
  if (!message.SerializeToString(&payload) || payload.empty() ||
      payload.size() > kMaxMessageBytes) {
    return {.outcome = TransactionOutcome::InvalidPayload};
  }
  const uint32_t wire_length = htole32(static_cast<uint32_t>(payload.size()));

  auto waiter = std::make_shared<PendingWaiter>();
  {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    SharedFD fd;
    {
      std::lock_guard<std::mutex> fd_lock(fd_mutex_);
      fd = fd_;
    }
    if (!fd->IsOpen()) {
      return {.outcome = TransactionOutcome::Disconnected};
    }
    {
      std::lock_guard<std::mutex> waiters_lock(waiters_mutex_);
      waiters_[request_id] = waiter;
    }
    if (!SendFramedBytes(fd, &wire_length, sizeof(wire_length)) ||
        !SendFramedBytes(fd, payload.data(), payload.size())) {
      fd->Shutdown(SHUT_RDWR);
      RemoveWaiter(request_id);
      return {.outcome = TransactionOutcome::Disconnected};
    }
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::unique_lock<std::mutex> lock(waiter->mutex);
  while (!waiter->done) {
    if (context != nullptr && context->IsCancelled()) {
      lock.unlock();
      RemoveWaiter(request_id);
      return {.outcome = TransactionOutcome::Cancelled};
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      lock.unlock();
      RemoveWaiter(request_id);
      return {.outcome = TransactionOutcome::TimedOut};
    }
    const auto slice = std::min(deadline, now + kStreamCancelPollInterval);
    waiter->cv.wait_until(lock, slice, [&waiter] { return waiter->done; });
  }
  if (waiter->disconnected) {
    return {.outcome = TransactionOutcome::Disconnected};
  }
  return {.outcome = TransactionOutcome::Replied,
          .reply = std::move(waiter->reply)};
}

int GuestLink::Subscribe(std::shared_ptr<SubscriberQueue> queue) {
  int id = -1;
  {
    std::lock_guard<std::mutex> lock(subscribers_mutex_);
    if (subscribers_closed_) {
      std::lock_guard<std::mutex> queue_lock(queue->mutex);
      queue->closed = true;
      return -1;
    }
    id = next_subscriber_id_++;
    subscribers_.emplace(id, std::move(queue));
  }
  subscribers_cv_.notify_all();
  return id;
}

void GuestLink::Unsubscribe(int id) {
  if (id < 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(subscribers_mutex_);
  subscribers_.erase(id);
}

bool GuestLink::WaitForSubscribers(size_t min_count,
                                   std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(subscribers_mutex_);
  subscribers_cv_.wait_for(lock, timeout, [this, min_count] {
    return subscribers_.size() >= min_count || subscribers_closed_;
  });
  return subscribers_.size() >= min_count;
}

void GuestLink::ServerLoop() {
  while (running_) {
    SharedFD client_fd;
    {
      std::lock_guard<std::mutex> lock(fd_mutex_);
      client_fd = fd_;
    }

    std::vector<PollSharedFd> poll_fds = {
        {.fd = stop_event_fd_, .events = POLLIN, .revents = 0},
        {.fd = server_fd_, .events = POLLIN, .revents = 0},
    };
    if (client_fd->IsOpen()) {
      poll_fds.push_back({.fd = client_fd, .events = POLLIN, .revents = 0});
    }

    const int ready = SharedFD::Poll(poll_fds, -1);
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    if (ready <= 0 ||
        (poll_fds[0].revents & (POLLIN | POLLERR | POLLNVAL)) != 0 ||
        (poll_fds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
      break;
    }

    if ((poll_fds[1].revents & POLLIN) != 0) {
      AcceptGuestConnection();
      continue;
    }

    if (poll_fds.size() > 2 &&
        (poll_fds[2].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
      if (!ReadAndDispatch(client_fd)) {
        DisconnectActiveGuest();
      }
    }
  }

  DisconnectActiveGuest();
}

void GuestLink::AcceptGuestConnection() {
  Result<Fd, int> accept_res = Fd::Accept(*server_fd_);
  if (!accept_res.has_value()) {
    const int err = accept_res.error().Value();
    if (running_ && err != EAGAIN && err != EWOULDBLOCK &&
        err != ECONNABORTED) {
      LOG(WARNING) << "Failed to accept guest AudioControl connection: "
                   << accept_res.error();
    }
    return;
  }
  SharedFD new_fd(std::move(*accept_res));
  if (expected_guest_cid_.has_value() &&
      !IsExpectedVsockPeer(new_fd, *expected_guest_cid_)) {
    return;
  }

  timeval timeout{};  // NOLINT(misc-include-cleaner): <sys/time.h>
  timeout.tv_sec = kSocketIoTimeoutSec;
  // NOLINTNEXTLINE(misc-include-cleaner): <sys/socket.h>
  new_fd->SetSockOpt(SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  // NOLINTNEXTLINE(misc-include-cleaner): <sys/socket.h>
  new_fd->SetSockOpt(SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  SharedFD old_fd;
  bool replaced_guest = false;
  {
    std::lock_guard<std::mutex> write_lock(write_mutex_);
    {
      std::lock_guard<std::mutex> fd_lock(fd_mutex_);
      old_fd = std::move(fd_);
      fd_ = std::move(new_fd);
      connected_ = true;
    }
    if (old_fd->IsOpen()) {
      replaced_guest = true;
      old_fd->Shutdown(SHUT_RDWR);
      FailAllWaiters();
    }
  }
  if (replaced_guest) {
    DisconnectSubscribers("guest AudioControl HAL reconnected");
  }
  LOG(INFO) << "Guest AudioControl HAL connected";
}

void GuestLink::DisconnectActiveGuest() {
  SharedFD old_fd;
  {
    std::lock_guard<std::mutex> lock(fd_mutex_);
    if (!fd_->IsOpen()) {
      return;
    }
    old_fd = std::move(fd_);
    connected_ = false;
  }
  old_fd->Shutdown(SHUT_RDWR);
  FailAllWaiters();
  DisconnectSubscribers("guest AudioControl HAL disconnected");
  LOG(INFO) << "Guest AudioControl HAL disconnected";
}

bool GuestLink::ReadAndDispatch(const SharedFD& fd) {
  uint32_t wire_length = 0;
  if (ReadExactBinary(fd, &wire_length) !=
      static_cast<ssize_t>(sizeof(wire_length))) {
    return false;
  }
  const uint32_t length = le32toh(wire_length);
  if (length == 0 || length > kMaxMessageBytes) {
    LOG(WARNING) << "Invalid guest AudioControl frame size: " << length;
    return false;
  }
  std::string payload(length, '\0');
  if (ReadExact(fd, payload.data(), payload.size()) !=
      static_cast<ssize_t>(length)) {
    return false;
  }
  HalMessage message;
  if (!message.ParseFromArray(payload.data(),
                              static_cast<int>(payload.size()))) {
    LOG(WARNING) << "Invalid guest AudioControl protobuf payload";
    return false;
  }
  Dispatch(message);
  return true;
}

void GuestLink::Dispatch(const HalMessage& message) {
  if (message.has_focus_change()) {
    FocusChange change;
    FillApiIdentity(message.focus_change().identity(),
                    change.mutable_identity());
    change.set_focus_change(
        static_cast<AudioFocusChange>(message.focus_change().focus_change()));
    Broadcast(change);
  }
  if (message.request_id() != 0) {
    ResolveWaiter(message.request_id(), message);
  }
}

void GuestLink::ResolveWaiter(uint64_t request_id, const HalMessage& reply) {
  std::shared_ptr<PendingWaiter> waiter;
  {
    std::lock_guard<std::mutex> lock(waiters_mutex_);
    auto it = waiters_.find(request_id);
    if (it == waiters_.end()) {
      return;
    }
    waiter = std::move(it->second);
    waiters_.erase(it);
  }
  {
    std::lock_guard<std::mutex> lock(waiter->mutex);
    waiter->reply = reply;
    waiter->done = true;
  }
  waiter->cv.notify_one();
}

void GuestLink::RemoveWaiter(uint64_t request_id) {
  std::lock_guard<std::mutex> lock(waiters_mutex_);
  waiters_.erase(request_id);
}

void GuestLink::FailAllWaiters() {
  std::map<uint64_t, std::shared_ptr<PendingWaiter>> pending;
  {
    std::lock_guard<std::mutex> lock(waiters_mutex_);
    pending.swap(waiters_);
  }
  for (auto& [id, waiter] : pending) {
    {
      std::lock_guard<std::mutex> lock(waiter->mutex);
      waiter->disconnected = true;
      waiter->done = true;
    }
    waiter->cv.notify_one();
  }
}

std::vector<std::shared_ptr<SubscriberQueue>> GuestLink::SnapshotSubscribers() {
  std::lock_guard<std::mutex> lock(subscribers_mutex_);
  std::vector<std::shared_ptr<SubscriberQueue>> snapshot;
  snapshot.reserve(subscribers_.size());
  for (const auto& [id, queue] : subscribers_) {
    snapshot.push_back(queue);
  }
  return snapshot;
}

void GuestLink::Broadcast(const FocusChange& change) {
  for (const auto& queue : SnapshotSubscribers()) {
    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      if (queue->closed) {
        continue;
      }
      if (queue->pending.size() >= kMaxSubscriberQueueSize) {
        queue->pending.pop_front();
      }
      queue->pending.push_back(change);
    }
    queue->cv.notify_one();
  }
}

void GuestLink::DisconnectSubscribers(const std::string& reason) {
  std::vector<std::shared_ptr<SubscriberQueue>> snapshot;
  {
    std::lock_guard<std::mutex> lock(subscribers_mutex_);
    snapshot.reserve(subscribers_.size());
    for (const auto& [id, queue] : subscribers_) {
      snapshot.push_back(queue);
    }
    subscribers_.clear();
  }
  for (const auto& queue : snapshot) {
    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      if (!queue->closed) {
        queue->closed = true;
        queue->close_reason = reason;
      }
    }
    queue->cv.notify_all();
  }
}

void GuestLink::CloseAllSubscribers() {
  std::vector<std::shared_ptr<SubscriberQueue>> snapshot;
  {
    std::lock_guard<std::mutex> lock(subscribers_mutex_);
    subscribers_closed_ = true;
    for (const auto& [id, queue] : subscribers_) {
      snapshot.push_back(queue);
    }
    subscribers_.clear();
  }
  subscribers_cv_.notify_all();
  for (const auto& queue : snapshot) {
    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      if (!queue->closed) {
        queue->closed = true;
        queue->close_reason = "CarAudioControl proxy shutting down";
      }
    }
    queue->cv.notify_all();
  }
}

CarAudioControlServiceImpl::CarAudioControlServiceImpl(
    GuestLink& link, std::chrono::milliseconds default_timeout)
    : link_(link), default_timeout_(default_timeout) {}

std::chrono::milliseconds CarAudioControlServiceImpl::Timeout(
    const grpc::ServerContext* context, int32_t timeout_ms) const {
  auto timeout =
      timeout_ms > 0 ? std::chrono::milliseconds(timeout_ms) : default_timeout_;
  timeout = std::min(
      timeout,
      std::chrono::duration_cast<std::chrono::milliseconds>(kMaxRpcTimeout));
  if (context != nullptr) {
    const auto deadline = context->deadline();
    const auto now = std::chrono::system_clock::now();
    if (deadline < std::chrono::system_clock::time_point::max()) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
      timeout =
          std::min(timeout, std::max(remaining, std::chrono::milliseconds(1)));
    }
  }
  return timeout;
}

grpc::Status CarAudioControlServiceImpl::RequestFocus(
    grpc::ServerContext* context, const RequestFocusRequest* request,
    FocusResponse* response) {
  ControllerMessage wire;
  auto* body = wire.mutable_request_focus();
  FillWireIdentity(request->identity(), body->mutable_identity());
  body->set_focus_gain(static_cast<int32_t>(request->focus_gain()));
  const TransactionResult result = link_.Transact(
      std::move(wire), Timeout(context, request->timeout_ms()), context);
  if (result.outcome == TransactionOutcome::Cancelled) {
    return grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled");
  }
  PopulateFocusResponse(result, response);
  return grpc::Status::OK;
}

grpc::Status CarAudioControlServiceImpl::AbandonFocus(
    grpc::ServerContext* context, const AbandonFocusRequest* request,
    FocusResponse* response) {
  ControllerMessage wire;
  FillWireIdentity(request->identity(),
                   wire.mutable_abandon_focus()->mutable_identity());
  const TransactionResult result = link_.Transact(
      std::move(wire), Timeout(context, request->timeout_ms()), context);
  if (result.outcome == TransactionOutcome::Cancelled) {
    return grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled");
  }
  PopulateFocusResponse(result, response);
  return grpc::Status::OK;
}

grpc::Status CarAudioControlServiceImpl::GetState(
    grpc::ServerContext* context, const GetStateRequest* request,
    AudioControlState* state) {
  if (!link_.Connected()) {
    state->set_connected(false);
    return grpc::Status::OK;
  }
  ControllerMessage wire;
  wire.mutable_get_state();
  const TransactionResult result = link_.Transact(
      std::move(wire), Timeout(context, request->timeout_ms()), context);
  if (result.outcome == TransactionOutcome::Cancelled) {
    return grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled");
  }
  if (result.outcome == TransactionOutcome::Disconnected) {
    state->set_connected(false);
    return grpc::Status::OK;
  }
  if (result.outcome == TransactionOutcome::TimedOut) {
    return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                        "timed out waiting for guest AudioControl HAL");
  }
  if (result.outcome != TransactionOutcome::Replied ||
      !result.reply.has_state()) {
    const std::string reason =
        result.outcome == TransactionOutcome::Replied &&
                result.reply.has_error()
            ? result.reply.error().reason()
            : "unexpected guest AudioControl HAL response";
    return grpc::Status(grpc::StatusCode::INTERNAL, reason);
  }

  const auto& wire_state = result.reply.state();
  state->set_connected(true);
  state->set_focus_listener_registered(wire_state.focus_listener_registered());
  state->set_gain_callback_registered(wire_state.gain_callback_registered());
  state->set_module_callback_registered(
      wire_state.module_callback_registered());
  for (const auto& entry : wire_state.entries()) {
    FocusChange* out = state->add_entries();
    FillApiIdentity(entry.identity(), out->mutable_identity());
    out->set_focus_change(static_cast<AudioFocusChange>(entry.focus_change()));
  }
  return grpc::Status::OK;
}

grpc::Status CarAudioControlServiceImpl::StreamFocusChanges(
    grpc::ServerContext* context, const StreamFocusChangesRequest*,
    grpc::ServerWriter<FocusChange>* writer) {
  auto queue = std::make_shared<SubscriberQueue>();
  SubscriptionGuard guard(link_, queue);

  while (!context->IsCancelled()) {
    FocusChange next;
    bool has_event = false;
    {
      std::unique_lock<std::mutex> lock(queue->mutex);
      queue->cv.wait_for(lock, kStreamCancelPollInterval, [&queue] {
        return !queue->pending.empty() || queue->closed;
      });
      if (!queue->pending.empty()) {
        next = std::move(queue->pending.front());
        queue->pending.pop_front();
        has_event = true;
      } else if (queue->closed) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                            queue->close_reason.empty()
                                ? "CarAudioControl proxy unavailable"
                                : queue->close_reason);
      }
    }
    if (has_event && !writer->Write(next)) {
      break;
    }
  }
  return grpc::Status::OK;
}

grpc::Status CarAudioControlServiceImpl::SendGainCallback(
    grpc::ServerContext* context, const GainCallbackRequest* request,
    CallbackResponse* response) {
  ControllerMessage wire;
  auto* body = wire.mutable_gain_callback();
  body->set_zone_id(request->zone_id());
  for (int reason : request->reasons()) {
    body->add_reasons(static_cast<int32_t>(reason));
  }
  for (const auto& gain : request->gains()) {
    auto* entry = body->add_gains();
    entry->set_device_address(gain.device_address());
    entry->set_gain_index(gain.gain_index());
  }
  const TransactionResult result = link_.Transact(
      std::move(wire), Timeout(context, request->timeout_ms()), context);
  if (result.outcome == TransactionOutcome::Cancelled) {
    return grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled");
  }
  PopulateCallbackResponse(result, response);
  return grpc::Status::OK;
}

grpc::Status CarAudioControlServiceImpl::SendPortsCallback(
    grpc::ServerContext* context, const PortsCallbackRequest* request,
    CallbackResponse* response) {
  ControllerMessage wire;
  auto* body = wire.mutable_ports_callback();
  for (const auto& port : request->ports()) {
    auto* out = body->add_ports();
    out->set_id(port.id());
    out->set_name(port.name());
    out->set_bus_address(port.bus_address());
    out->set_min_mb(port.min_mb());
    out->set_max_mb(port.max_mb());
    out->set_default_mb(port.default_mb());
    out->set_step_mb(port.step_mb());
  }
  const TransactionResult result = link_.Transact(
      std::move(wire), Timeout(context, request->timeout_ms()), context);
  if (result.outcome == TransactionOutcome::Cancelled) {
    return grpc::Status(grpc::StatusCode::CANCELLED, "request cancelled");
  }
  PopulateCallbackResponse(result, response);
  return grpc::Status::OK;
}

}  // namespace cuttlefish
