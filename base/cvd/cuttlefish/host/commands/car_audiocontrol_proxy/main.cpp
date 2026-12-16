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

#include <errno.h>
#include <grpcpp/ext/proto_server_reflection_plugin.h>
#include <grpcpp/health_check_service_interface.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/log.h"

#include "cuttlefish/common/libs/fs/shared_fd.h"
#include "cuttlefish/common/libs/utils/files.h"
#include "cuttlefish/flag_parser/flag.h"
#include "cuttlefish/flag_parser/gflags_compat.h"
#include "cuttlefish/flag_parser/shared_fd_flag.h"
#include "cuttlefish/host/commands/car_audiocontrol_proxy/car_audiocontrol_proxy.h"
#include "cuttlefish/host/libs/config/logging.h"
#include "cuttlefish/result/expect.h"
#include "cuttlefish/result/result_type.h"

namespace cuttlefish {
namespace {

constexpr auto kShutdownDrainDeadline = std::chrono::milliseconds(500);
constexpr mode_t kGrpcSocketMode = 0660;
constexpr char kCvdNetworkGroup[] = "cvdnetwork";

struct ProxyFlags {
  std::string grpc_uds_path;
  SharedFD server_fd;
  int default_timeout_ms = 5000;
  int vsock_guest_cid = 0;
};

Result<ProxyFlags> ParseFlags(int argc, char** argv) {
  ProxyFlags flag_values;
  std::vector<Flag> flags;
  flags.emplace_back(
      GflagsCompatFlag("grpc_uds_path", flag_values.grpc_uds_path)
          .Help("Unix socket path for the gRPC server"));
  flags.emplace_back(
      SharedFDFlag("server_fd", flag_values.server_fd)
          .Help("Inherited listening vsock server fd from run_cvd"));
  flags.emplace_back(
      GflagsCompatFlag("default_timeout_ms", flag_values.default_timeout_ms)
          .Help("Default response timeout in milliseconds when timeout_ms is "
                "0"));
  flags.emplace_back(
      GflagsCompatFlag("vsock_guest_cid", flag_values.vsock_guest_cid)
          .Help("Expected guest vsock CID in kernel vsock mode (0 disables "
                "peer CID check)"));
  flags.emplace_back(HelpFlag(flags));

  std::vector<std::string> args(argv + 1, argv + argc);
  CF_EXPECT(ConsumeFlags(flags, args, {.fail_on_unexpected_argument = true}),
            "Failed to parse command line flags");
  CF_EXPECT(!flag_values.grpc_uds_path.empty(), "--grpc_uds_path is required");
  CF_EXPECT(flag_values.server_fd->IsOpen(), "--server_fd is required");
  CF_EXPECT(flag_values.default_timeout_ms > 0,
            "--default_timeout_ms must be positive");
  CF_EXPECT(flag_values.vsock_guest_cid >= 0,
            "--vsock_guest_cid must be non-negative");
  return flag_values;
}

Result<void> CarAudioControlProxyMain(int argc, char** argv) {
  DefaultSubprocessLogging(argv);
  ProxyFlags flags = CF_EXPECT(ParseFlags(argc, argv));

  signal(SIGPIPE, SIG_IGN);

  sigset_t signal_mask;  // NOLINT(misc-include-cleaner): <signal.h>
  sigemptyset(&signal_mask);
  sigaddset(&signal_mask, SIGINT);
  sigaddset(&signal_mask, SIGTERM);
  const int sig_err = pthread_sigmask(SIG_BLOCK, &signal_mask, nullptr);
  CF_EXPECTF(sig_err == 0, "Failed to block termination signals: {}", sig_err);

  if (unlink(flags.grpc_uds_path.c_str()) != 0 && errno != ENOENT) {
    return CF_ERRNO("Failed to remove stale socket " << flags.grpc_uds_path);
  }

  const std::optional<uint32_t> expected_guest_cid =
      flags.vsock_guest_cid > 0
          ? std::make_optional(static_cast<uint32_t>(flags.vsock_guest_cid))
          : std::nullopt;
  GuestLink link(std::move(flags.server_fd), expected_guest_cid);
  link.Start();

  CarAudioControlServiceImpl service(
      link, std::chrono::milliseconds(flags.default_timeout_ms));
  grpc::EnableDefaultHealthCheckService(true);
  grpc::reflection::InitProtoReflectionServerBuilderPlugin();
  grpc::ServerBuilder builder;
  builder.AddListeningPort("unix:" + flags.grpc_uds_path,
                           grpc::InsecureServerCredentials());
  builder.RegisterService(&service);
  const mode_t previous_umask = umask(0117);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  umask(previous_umask);
  CF_EXPECTF(server != nullptr, "Failed to start gRPC server on {}",
             flags.grpc_uds_path);
  if (chmod(flags.grpc_uds_path.c_str(), kGrpcSocketMode) != 0) {
    const int err = errno;
    link.Stop();
    server->Shutdown(std::chrono::system_clock::now() + kShutdownDrainDeadline);
    server->Wait();
    unlink(flags.grpc_uds_path.c_str());
    errno = err;
    return CF_ERRNO("Failed to set permissions on " << flags.grpc_uds_path);
  }
  if (auto group_res = ChangeGroup(flags.grpc_uds_path, kCvdNetworkGroup);
      !group_res.has_value()) {
    LOG(WARNING) << "Failed to set group '" << kCvdNetworkGroup << "' on "
                 << flags.grpc_uds_path << ": " << group_res.error();
  }

  LOG(INFO) << "Car audio control proxy listening on " << flags.grpc_uds_path;
  int received_signal = 0;
  sigwait(&signal_mask, &received_signal);

  link.Stop();
  server->Shutdown(std::chrono::system_clock::now() + kShutdownDrainDeadline);
  server->Wait();
  unlink(flags.grpc_uds_path.c_str());
  return {};
}

}  // namespace
}  // namespace cuttlefish

int main(int argc, char** argv) {
  cuttlefish::Result<void> result =
      cuttlefish::CarAudioControlProxyMain(argc, argv);
  if (!result.has_value()) {
    LOG(ERROR) << result.error();
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
