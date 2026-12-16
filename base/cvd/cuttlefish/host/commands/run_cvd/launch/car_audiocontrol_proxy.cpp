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
#include "cuttlefish/host/commands/run_cvd/launch/car_audiocontrol_proxy.h"

#include <sys/socket.h>  // IWYU pragma: keep: SOCK_STREAM

#include <optional>
#include <string>
#include <utility>

#include "cuttlefish/common/libs/fs/fd.h"
#include "cuttlefish/files/file_exists.h"
#include "cuttlefish/host/commands/run_cvd/launch/grpc_socket_creator.h"
#include "cuttlefish/host/libs/config/cuttlefish_config.h"
#include "cuttlefish/host/libs/config/known_paths.h"
#include "cuttlefish/host/libs/feature/command_source.h"
#include "cuttlefish/process/command.h"
#include "cuttlefish/result/result.h"

namespace cuttlefish {

Result<std::optional<MonitorCommand>> CarAudioControlProxy(
    const CuttlefishConfig::InstanceSpecific& instance,
    GrpcSocketCreator& grpc_socket) {
  if (!instance.enable_car_audiocontrol_proxy() ||
      instance.audiocontrol_server_port() <= 0) {
    return std::nullopt;
  }
  const std::string binary = CarAudioControlProxyBinary();
  CF_EXPECTF(FileExists(binary),
             "Failed to find car_audiocontrol_proxy binary: {}", binary);

  const int port = instance.audiocontrol_server_port();
  Fd socket = CF_EXPECT(
      Fd::VsockServer(port, SOCK_STREAM,
                      instance.vhost_user_vsock()
                          ? std::make_optional(instance.vsock_guest_cid())
                          : std::nullopt));

  Command command =
      Command(binary)
          .AddParameter("--grpc_uds_path=",
                        grpc_socket.CreateGrpcSocket("CarAudioControlProxy"))
          .AddParameter("--server_fd=", std::move(socket));
  if (!instance.vhost_user_vsock()) {
    command.AddParameter("--vsock_guest_cid=", instance.vsock_guest_cid());
  }
  return MonitorCommand(std::move(command), /*is_critical=*/false);
}

}  // namespace cuttlefish
