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
#include <gmock/gmock.h>
#include <grpcpp/client_context.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <grpcpp/support/status_code_enum.h>
#include <gtest/gtest.h>
#include <stdlib.h>
#include <sys/socket.h>  // IWYU pragma: keep: SOCK_STREAM, SOL_SOCKET, SO_RCVTIMEO, SO_SNDTIMEO
#include <sys/time.h>  // IWYU pragma: keep: timeval
#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "cuttlefish/common/libs/fs/shared_buf.h"
#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol.grpc.pb.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol.pb.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol_wire.pb.h"

namespace cuttlefish {
namespace {

using caraudiocontrol::AbandonFocusRequest;
using caraudiocontrol::AudioControlState;
using caraudiocontrol::CallbackResponse;
using caraudiocontrol::CarAudioControlService;
using caraudiocontrol::FocusChange;
using caraudiocontrol::FocusResponse;
using caraudiocontrol::GainCallbackRequest;
using caraudiocontrol::GetStateRequest;
using caraudiocontrol::PortsCallbackRequest;
using caraudiocontrol::RequestFocusRequest;
using caraudiocontrol::StreamFocusChangesRequest;
using caraudiocontrol::wire::ControllerMessage;
using caraudiocontrol::wire::HalMessage;
using ::testing::HasSubstr;

class ScopedTempDir {
 public:
  ScopedTempDir() {
    std::string dir_template =
        (std::filesystem::temp_directory_path() / "car_ac_proxy_XXXXXX")
            .string();
    char* created = ::mkdtemp(dir_template.data());
    EXPECT_NE(created, nullptr);
    if (created != nullptr) {
      path_ = created;
    }
  }

  ~ScopedTempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }

  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

bool SendGuestWire(const SharedFD& fd, const HalMessage& message) {
  std::string payload;
  if (!message.SerializeToString(&payload)) {
    return false;
  }
  const uint32_t wire_length = htole32(static_cast<uint32_t>(payload.size()));
  return WriteAll(fd, reinterpret_cast<const char*>(&wire_length),
                  sizeof(wire_length)) ==
             static_cast<ssize_t>(sizeof(wire_length)) &&
         WriteAll(fd, payload) == static_cast<ssize_t>(payload.size());
}

bool ReadHostWire(const SharedFD& fd, ControllerMessage* out) {
  uint32_t wire_length = 0;
  if (ReadExactBinary(fd, &wire_length) !=
      static_cast<ssize_t>(sizeof(wire_length))) {
    return false;
  }
  const uint32_t length = le32toh(wire_length);
  if (length == 0 || length > 64 * 1024) {
    return false;
  }
  std::string payload(length, '\0');
  if (ReadExact(fd, payload.data(), payload.size()) !=
      static_cast<ssize_t>(length)) {
    return false;
  }
  return out->ParseFromArray(payload.data(), static_cast<int>(payload.size()));
}

class ScopedThread {
 public:
  template <typename Fn>
  explicit ScopedThread(Fn&& fn) : thread_(std::forward<Fn>(fn)) {}
  ~ScopedThread() { Join(); }
  void Join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::thread thread_;
};

class ProxyHarness {
 public:
  explicit ProxyHarness(
      std::chrono::milliseconds default_timeout =
          std::chrono::milliseconds(500),
      std::optional<uint32_t> expected_guest_cid = std::nullopt)
      : vsock_path_(temp_dir_.path() + "/host_vsock.sock"),
        server_fd_(SharedFD::SocketLocalServer(vsock_path_,
                                               /*is_abstract=*/false,
                                               SOCK_STREAM, 0600)),
        link_(server_fd_, expected_guest_cid),
        service_(link_, default_timeout) {
    EXPECT_TRUE(server_fd_->IsOpen());
    const std::string grpc_path = temp_dir_.path() + "/proxy.sock";
    grpc::ServerBuilder builder;
    builder.AddListeningPort("unix:" + grpc_path,
                             grpc::InsecureServerCredentials());
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    EXPECT_NE(server_, nullptr);
    stub_ = CarAudioControlService::NewStub(grpc::CreateChannel(
        "unix:" + grpc_path, grpc::InsecureChannelCredentials()));
    link_.Start();
  }

  ~ProxyHarness() {
    link_.Stop();
    if (server_) {
      server_->Shutdown(std::chrono::system_clock::now() +
                        std::chrono::milliseconds(200));
      server_->Wait();
    }
  }

  SharedFD ConnectSimulatedGuest() {
    SharedFD client = SharedFD::SocketLocalClient(
        vsock_path_, /*is_abstract=*/false, SOCK_STREAM, /*timeout_seconds=*/2);
    EXPECT_TRUE(client->IsOpen());
    if (client->IsOpen()) {
      timeval timeout{};  // NOLINT(misc-include-cleaner): <sys/time.h>
      timeout.tv_sec = 2;
      // NOLINTNEXTLINE(misc-include-cleaner): <sys/socket.h>
      client->SetSockOpt(SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      // NOLINTNEXTLINE(misc-include-cleaner): <sys/socket.h>
      client->SetSockOpt(SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!link_.Connected() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(link_.Connected());
    return client;
  }

  SharedFD ConnectRawClient() {
    SharedFD client = SharedFD::SocketLocalClient(
        vsock_path_, /*is_abstract=*/false, SOCK_STREAM, /*timeout_seconds=*/2);
    EXPECT_TRUE(client->IsOpen());
    return client;
  }

  CarAudioControlService::Stub& stub() { return *stub_; }
  GuestLink& link() { return link_; }

 private:
  ScopedTempDir temp_dir_;
  std::string vsock_path_;
  SharedFD server_fd_;
  GuestLink link_;
  CarAudioControlServiceImpl service_;
  std::unique_ptr<grpc::Server> server_;
  std::unique_ptr<CarAudioControlService::Stub> stub_;
};

TEST(CarAudioControlProxyTest,
     ReportsDisconnectedAndStopsCleanlyWhileAccepting) {
  ProxyHarness harness;
  grpc::ClientContext ctx;
  GetStateRequest req;
  AudioControlState state;
  ASSERT_TRUE(harness.stub().GetState(&ctx, req, &state).ok());
  EXPECT_FALSE(state.connected());
}

TEST(CarAudioControlProxyTest, GetStateFocusAndCallbacksRoundTripOverProtobuf) {
  ProxyHarness harness;
  SharedFD guest = harness.ConnectSimulatedGuest();

  ScopedThread guest_thread([&guest] {
    ControllerMessage msg;
    ASSERT_TRUE(ReadHostWire(guest, &msg));
    ASSERT_TRUE(msg.has_get_state());
    HalMessage state_reply;
    state_reply.set_request_id(msg.request_id());
    state_reply.mutable_state()->set_focus_listener_registered(true);
    state_reply.mutable_state()->set_gain_callback_registered(true);
    state_reply.mutable_state()->set_module_callback_registered(true);
    ASSERT_TRUE(SendGuestWire(guest, state_reply));

    ASSERT_TRUE(ReadHostWire(guest, &msg));
    ASSERT_TRUE(msg.has_request_focus());
    HalMessage focus_reply;
    focus_reply.set_request_id(msg.request_id());
    *focus_reply.mutable_focus_change()->mutable_identity() =
        msg.request_focus().identity();
    focus_reply.mutable_focus_change()->set_focus_change(
        msg.request_focus().focus_gain());
    ASSERT_TRUE(SendGuestWire(guest, focus_reply));

    ASSERT_TRUE(ReadHostWire(guest, &msg));
    ASSERT_TRUE(msg.has_gain_callback());
    ASSERT_EQ(msg.gain_callback().reasons_size(), 1);
    EXPECT_EQ(msg.gain_callback().reasons(0),
              static_cast<int32_t>(caraudiocontrol::REASON_OTHER));
    HalMessage gain_ack;
    gain_ack.set_request_id(msg.request_id());
    gain_ack.mutable_ack();
    ASSERT_TRUE(SendGuestWire(guest, gain_ack));

    ASSERT_TRUE(ReadHostWire(guest, &msg));
    ASSERT_TRUE(msg.has_ports_callback());
    ASSERT_EQ(msg.ports_callback().ports_size(), 1);
    HalMessage ports_ack;
    ports_ack.set_request_id(msg.request_id());
    ports_ack.mutable_ack();
    ASSERT_TRUE(SendGuestWire(guest, ports_ack));
  });

  {
    grpc::ClientContext ctx;
    GetStateRequest req;
    AudioControlState state;
    ASSERT_TRUE(harness.stub().GetState(&ctx, req, &state).ok());
    EXPECT_TRUE(state.connected());
    EXPECT_TRUE(state.focus_listener_registered());
    EXPECT_TRUE(state.gain_callback_registered());
    EXPECT_TRUE(state.module_callback_registered());
  }

  {
    grpc::ClientContext ctx;
    RequestFocusRequest req;
    req.mutable_identity()->set_zone_id(0);
    req.mutable_identity()->set_usage(
        caraudiocontrol::USAGE_VOICE_COMMUNICATION);
    req.mutable_identity()->set_content_type(
        caraudiocontrol::CONTENT_TYPE_SPEECH);
    req.set_focus_gain(caraudiocontrol::FOCUS_GAIN_TRANSIENT);
    FocusResponse resp;
    ASSERT_TRUE(harness.stub().RequestFocus(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.status(), FocusResponse::GRANTED);
    EXPECT_EQ(resp.focus_change(), caraudiocontrol::FOCUS_GAIN_TRANSIENT);
  }

  {
    grpc::ClientContext ctx;
    GainCallbackRequest req;
    req.set_zone_id(0);
    req.add_reasons(caraudiocontrol::REASON_OTHER);
    auto* entry = req.add_gains();
    entry->set_device_address("BUS00_MEDIA_CARD_0_DEV_0");
    entry->set_gain_index(18);
    CallbackResponse resp;
    ASSERT_TRUE(harness.stub().SendGainCallback(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.status(), CallbackResponse::OK);
  }

  {
    grpc::ClientContext ctx;
    PortsCallbackRequest req;
    auto* port = req.add_ports();
    port->set_id(100);
    port->set_name("volume_bus0_usage_main");
    port->set_bus_address("BUS00_MEDIA_CARD_0_DEV_0");
    port->set_min_mb(-8800);
    port->set_max_mb(700);
    port->set_default_mb(-4550);
    port->set_step_mb(250);
    CallbackResponse resp;
    ASSERT_TRUE(harness.stub().SendPortsCallback(&ctx, req, &resp).ok());
    EXPECT_EQ(resp.status(), CallbackResponse::OK);
  }

  guest_thread.Join();
}

TEST(CarAudioControlProxyTest, StreamReceivesUnsolicitedFocusPreemption) {
  ProxyHarness harness;
  SharedFD guest = harness.ConnectSimulatedGuest();

  grpc::ClientContext stream_ctx;
  stream_ctx.set_deadline(std::chrono::system_clock::now() +
                          std::chrono::seconds(5));
  StreamFocusChangesRequest stream_req;
  auto reader = harness.stub().StreamFocusChanges(&stream_ctx, stream_req);
  ASSERT_TRUE(harness.link().WaitForSubscribers(1, std::chrono::seconds(2)));

  HalMessage event;
  event.set_request_id(0);
  auto* change = event.mutable_focus_change();
  change->mutable_identity()->set_zone_id(0);
  change->mutable_identity()->set_usage(static_cast<int32_t>(
      caraudiocontrol::USAGE_ASSISTANCE_NAVIGATION_GUIDANCE));
  change->mutable_identity()->set_content_type(
      static_cast<int32_t>(caraudiocontrol::CONTENT_TYPE_SPEECH));
  change->set_focus_change(
      static_cast<int32_t>(caraudiocontrol::FOCUS_LOSS_TRANSIENT));
  ASSERT_TRUE(SendGuestWire(guest, event));

  FocusChange received;
  ASSERT_TRUE(reader->Read(&received));
  EXPECT_EQ(received.focus_change(), caraudiocontrol::FOCUS_LOSS_TRANSIENT);
  EXPECT_EQ(received.identity().usage(),
            caraudiocontrol::USAGE_ASSISTANCE_NAVIGATION_GUIDANCE);

  guest->Close();
  EXPECT_FALSE(reader->Read(&received));
  EXPECT_EQ(reader->Finish().error_code(), grpc::StatusCode::UNAVAILABLE);
}

TEST(CarAudioControlProxyTest, DisconnectFailsPendingRpcAsUnavailable) {
  ProxyHarness harness(std::chrono::seconds(2));
  SharedFD guest = harness.ConnectSimulatedGuest();

  ScopedThread guest_thread([&guest] {
    ControllerMessage msg;
    ASSERT_TRUE(ReadHostWire(guest, &msg));
    guest->Close();
  });

  grpc::ClientContext ctx;
  AbandonFocusRequest req;
  req.mutable_identity()->set_zone_id(0);
  req.mutable_identity()->set_usage(caraudiocontrol::USAGE_MEDIA);
  FocusResponse resp;
  ASSERT_TRUE(harness.stub().AbandonFocus(&ctx, req, &resp).ok());
  EXPECT_EQ(resp.status(), FocusResponse::UNAVAILABLE);
  EXPECT_THAT(resp.reason(), HasSubstr("not connected"));

  guest_thread.Join();
}

TEST(CarAudioControlProxyTest, RejectsNonVsockPeerWhenGuestCidExpected) {
  ProxyHarness harness(std::chrono::milliseconds(500),
                       /*expected_guest_cid=*/3);
  SharedFD bogus_peer = harness.ConnectRawClient();
  // Peer is AF_UNIX, not AF_VSOCK CID 3; proxy must close it and stay
  // disconnected.
  char byte = 0;
  const auto read_res = bogus_peer->Read(&byte, 1);
  EXPECT_TRUE(!read_res.has_value() || *read_res == 0u);
  EXPECT_FALSE(harness.link().Connected());
}

TEST(CarAudioControlProxyTest, GetStateReturnsDeadlineExceededOnTimeout) {
  ProxyHarness harness(std::chrono::milliseconds(150));
  SharedFD guest = harness.ConnectSimulatedGuest();

  grpc::ClientContext ctx;
  GetStateRequest req;
  AudioControlState state;
  const grpc::Status status = harness.stub().GetState(&ctx, req, &state);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  guest->Close();
}

}  // namespace
}  // namespace cuttlefish
