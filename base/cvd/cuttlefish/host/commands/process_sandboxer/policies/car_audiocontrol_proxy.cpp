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
#include <linux/filter.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include <vector>

#include "sandboxed_api/sandbox2/policybuilder.h"
#include "sandboxed_api/sandbox2/util/bpf_helper.h"

#include "cuttlefish/host/commands/process_sandboxer/policies.h"

namespace cuttlefish::process_sandboxer {

sandbox2::PolicyBuilder CarAudioControlProxyPolicy(const HostInfo& host) {
  return BaselinePolicy(host, host.HostToolExe("car_audiocontrol_proxy"))
      .AddDirectory(host.InstanceUdsDir(), /* is_ro= */ false)
      .AddDirectory(host.log_dir, /* is_ro= */ false)
      .AddFile("/dev/urandom")  // For gRPC
      .AddFile("/etc/group")    // For ChangeGroup("cvdnetwork")
      .AddFile(host.cuttlefish_config_path)
      .AddPolicyOnSyscalls(
          {__NR_getsockopt, __NR_setsockopt},
          [](bpf_labels& labels) -> std::vector<sock_filter> {
            return {
                ARG_32(1),  // level
                JNE32(SOL_SOCKET,
                      JUMP(&labels, cf_car_audiocontrol_proxy_sockopt_end)),
                ARG_32(2),  // optname
                JEQ32(SO_ACCEPTCONN, ALLOW),
                JEQ32(SO_ERROR, ALLOW),
                JEQ32(SO_RCVTIMEO, ALLOW),
                JEQ32(SO_REUSEADDR, ALLOW),
                JEQ32(SO_REUSEPORT, ALLOW),
                JEQ32(SO_SNDTIMEO, ALLOW),
                LABEL(&labels, cf_car_audiocontrol_proxy_sockopt_end),
            };
          })
      .AddPolicyOnSyscall(__NR_socket, {ARG_32(0), JEQ32(AF_UNIX, ALLOW),
                                        JEQ32(AF_INET, ERRNO(EACCES)),
                                        JEQ32(AF_INET6, ERRNO(EACCES))})
      .AllowDup()
      .AllowEventFd()
      .AllowHandleSignals()
      .AllowSafeFcntl()
      .AllowSelect()
      .AllowSleep()
      .AllowSyscall(__NR_bind)
      .AllowSyscall(__NR_clone)  // multithreading
      .AllowSyscall(__NR_fchmodat)
      .AllowSyscall(__NR_fchownat)
      .AllowSyscall(__NR_getpeername)
      .AllowSyscall(__NR_getsockname)
      .AllowSyscall(__NR_listen)
      .AddPolicyOnSyscall(__NR_madvise,
                          {ARG_32(2), JEQ32(MADV_DONTNEED, ALLOW)})
      .AllowSyscall(__NR_ppoll)
      .AllowSyscall(__NR_recvfrom)
      .AllowSyscall(__NR_recvmsg)
      .AllowSyscall(__NR_rt_sigtimedwait)
      .AllowSyscall(__NR_sched_getparam)
      .AllowSyscall(__NR_sched_getscheduler)
      .AllowSyscall(__NR_sched_yield)
      .AllowSyscall(__NR_sendmsg)
      .AllowSyscall(__NR_sendto)
      .AllowSyscall(__NR_shutdown)
      .AllowSyscall(__NR_umask)
      .AllowSyscall(__NR_unlinkat)
#ifdef __NR_chmod
      .AllowSyscall(__NR_chmod)
#endif
#ifdef __NR_chown
      .AllowSyscall(__NR_chown)
#endif
#ifdef __NR_poll
      .AllowSyscall(__NR_poll)
#endif
#ifdef __NR_unlink
      .AllowSyscall(__NR_unlink)
#endif
      .AllowSyscalls({__NR_accept, __NR_accept4})
      .AllowTCGETS();
}

}  // namespace cuttlefish::process_sandboxer
