/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

// Disable warnings about unused parameters for kernel functions
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <algorithm>
#include <atomic>
#include <optional>
#include <array>
#include <map>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include <chrono>
#include <string>
#include <cstring>
#include <random>

#if REX_PLATFORM_MAC
#include <sys/select.h>
#endif

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/kernel/xam/module.h>
#include <rex/kernel/xam/private.h>
#include <rex/kernel/xam/online.h>
#include <rex/kernel/xboxkrnl/error.h>
#include <rex/kernel/xboxkrnl/threading.h>
#include <set>

#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/net/socket.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/string.h>
#include <rex/system/kernel_state.h>
#include <rex/system/user_module.h>
#include <rex/system/xevent.h>
#include <rex/system/xnet_tunnel.h>
#include <rex/system/xsocket.h>
#include <rex/system/xthread.h>
#include <rex/system/xtypes.h>

#if REX_PLATFORM_WIN32
// NOTE: must be included last as it expects windows.h to already be included.
#define _WINSOCK_DEPRECATED_NO_WARNINGS  // inet_addr
#include <winsock2.h>                    // NOLINT(build/include_order)
#include <ws2tcpip.h>                    // NOLINT(build/include_order)
#elif REX_PLATFORM_LINUX || REX_PLATFORM_MAC
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <sys/socket.h>
#endif

namespace rex {
namespace kernel {
namespace xam {
using namespace rex::system;
using namespace rex::system::xam;

// https://github.com/G91/TitanOffLine/blob/1e692d9bb9dfac386d08045ccdadf4ae3227bb5e/xkelib/xam/xamNet.h
enum {
  XNCALLER_INVALID = 0x0,
  XNCALLER_TITLE = 0x1,
  XNCALLER_SYSAPP = 0x2,
  XNCALLER_XBDM = 0x3,
  XNCALLER_TEST = 0x4,
  NUM_XNCALLER_TYPES = 0x4,
};

// https://github.com/pmrowla/hl2sdk-csgo/blob/master/common/xbox/xboxstubs.h
typedef struct {
  // FYI: IN_ADDR should be in network-byte order.
  in_addr ina;                    // IP address (zero if not static/DHCP)
  in_addr inaOnline;              // Online IP address (zero if not online)
  rex::be<uint16_t> wPortOnline;  // Online port
  uint8_t abEnet[6];              // Ethernet MAC address
  uint8_t abOnline[20];           // Online identification
} XNADDR;

typedef struct {
  rex::be<int32_t> status;
  rex::be<uint32_t> cina;
  in_addr aina[8];
} XNDNS;

typedef struct {
  uint8_t flags;
  uint8_t reserved;
  rex::be<uint16_t> probes_xmit;
  rex::be<uint16_t> probes_recv;
  rex::be<uint16_t> data_len;
  rex::be<uint32_t> data_ptr;
  rex::be<uint16_t> rtt_min_in_msecs;
  rex::be<uint16_t> rtt_med_in_msecs;
  rex::be<uint32_t> up_bits_per_sec;
  rex::be<uint32_t> down_bits_per_sec;
} XNQOSINFO;

typedef struct {
  rex::be<uint32_t> count;
  rex::be<uint32_t> count_pending;
  XNQOSINFO info[1];
} XNQOS;

struct Xsockaddr_t {
  rex::be<uint16_t> sa_family;
  char sa_data[14];
};

struct X_WSADATA {
  rex::be<uint16_t> version;
  rex::be<uint16_t> version_high;
  char description[256 + 1];
  char system_status[128 + 1];
  rex::be<uint16_t> max_sockets;
  rex::be<uint16_t> max_udpdg;
  rex::be<uint32_t> vendor_info_ptr;
};

struct XWSABUF {
  rex::be<uint32_t> len;
  rex::be<uint32_t> buf_ptr;
};

struct XWSAOVERLAPPED {
  rex::be<uint32_t> internal;
  rex::be<uint32_t> internal_high;
  union {
    struct {
      rex::be<uint32_t> low;
      rex::be<uint32_t> high;
    } offset;  // must be named to avoid GCC error
    rex::be<uint32_t> pointer;
  };
  rex::be<uint32_t> event_handle;
};

void LoadSockaddr(const uint8_t* ptr, sockaddr* out_addr) {
  out_addr->sa_family = memory::load_and_swap<uint16_t>(ptr + 0);
  switch (out_addr->sa_family) {
    case AF_INET: {
      auto in_addr = reinterpret_cast<sockaddr_in*>(out_addr);
      in_addr->sin_port = memory::load_and_swap<uint16_t>(ptr + 2);
      // Maybe? Depends on type.
      in_addr->sin_addr.s_addr = *(uint32_t*)(ptr + 4);
      break;
    }
    default:
      assert_unhandled_case(out_addr->sa_family);
      break;
  }
}

void StoreSockaddr(const sockaddr& addr, uint8_t* ptr) {
  switch (addr.sa_family) {
    case AF_UNSPEC:
      std::memset(ptr, 0, sizeof(addr));
      break;
    case AF_INET: {
      auto& in_addr = reinterpret_cast<const sockaddr_in&>(addr);
      memory::store_and_swap<uint16_t>(ptr + 0, in_addr.sin_family);
      memory::store_and_swap<uint16_t>(ptr + 2, in_addr.sin_port);
      // Maybe? Depends on type.
      memory::store_and_swap<uint32_t>(ptr + 4, in_addr.sin_addr.s_addr);
      break;
    }
    default:
      assert_unhandled_case(addr.sa_family);
      break;
  }
}

// https://github.com/joolswills/mameox/blob/master/MAMEoX/Sources/xbox_Network.cpp#L136
struct XNetStartupParams {
  uint8_t cfgSizeOfStruct;
  uint8_t cfgFlags;
  uint8_t cfgSockMaxDgramSockets;
  uint8_t cfgSockMaxStreamSockets;
  uint8_t cfgSockDefaultRecvBufsizeInK;
  uint8_t cfgSockDefaultSendBufsizeInK;
  uint8_t cfgKeyRegMax;
  uint8_t cfgSecRegMax;
  uint8_t cfgQosDataLimitDiv4;
  uint8_t cfgQosProbeTimeoutInSeconds;
  uint8_t cfgQosProbeRetries;
  uint8_t cfgQosSrvMaxSimultaneousResponses;
  uint8_t cfgQosPairWaitTimeInSeconds;
};

XNetStartupParams xnet_startup_params = {};

u32 NetDll_XNetStartup_entry(u32 caller, ppc_ptr_t<XNetStartupParams> params) {
  if (params) {
    assert_true(params->cfgSizeOfStruct == sizeof(XNetStartupParams));
    std::memcpy(&xnet_startup_params, params, sizeof(XNetStartupParams));
  }

  auto xam = REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex");

  /*
  if (!xam->xnet()) {
    auto xnet = new XNet(REX_KERNEL_STATE());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return 0;
}

u32 NetDll_XNetCleanup_entry(u32 caller, mapped_void params) {
  auto xam = REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex");
  // auto xnet = xam->xnet();
  // xam->set_xnet(nullptr);

  // TODO: Shut down and delete.
  // delete xnet;

  return 0;
}

u32 NetDll_XNetGetOpt_entry(u32 one, u32 option_id, mapped_void buffer_ptr,
                            mapped_u32 buffer_size) {
  assert_true(one == 1);
  switch (option_id) {
    case 1:
      if (*buffer_size < sizeof(XNetStartupParams)) {
        *buffer_size = sizeof(XNetStartupParams);
        return 0x2738;  // WSAEMSGSIZE
      }
      std::memcpy(buffer_ptr, &xnet_startup_params, sizeof(XNetStartupParams));
      return 0;
    default:
      REXKRNL_ERROR("NetDll_XNetGetOpt: option {} unimplemented", option_id);
      return 0x2726;  // WSAEINVAL
  }
}

// Titles draw gameplay choices from XNetRandom, not only network nonces: FM4 picks its race
// music with it (i2kiselev/fm4-static-recomp#57), so constant bytes fix the song order.
// Play between copies of a title over a real network. Off: the title sees no network, as without this.
#if REX_PLATFORM_WIN32
using NetSocket = SOCKET;
using NetAddrLen = int;
constexpr NetSocket kNoSocket = INVALID_SOCKET;
inline void SetReceiveTimeout(NetSocket s, uint32_t ms) {
  DWORD value = ms;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
}
#else
using NetSocket = int;
using NetAddrLen = socklen_t;
constexpr NetSocket kNoSocket = -1;
inline void SetReceiveTimeout(NetSocket s, uint32_t ms) {
  timeval value{};
  value.tv_sec = ms / 1000;
  value.tv_usec = (ms % 1000) * 1000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
}
#endif

REXCVAR_DEFINE_STRING(xnet_title_server_info, "", "Kernel",
                      "A title's own services: the text its one title server carries when the title asks with no "
                      "filter (set by the title-specific code: the title matches it to pick its servers)");
REXCVAR_DEFINE_INT32(xnet_title_services_port, 0, "Kernel",
                     "A title's own services (LSP): its connections to the stand-in server 10.77.254.1 go to this TCP "
                     "port on this PC (set by the title-specific code that answers them; 0: none)");
REXCVAR_DEFINE_BOOL(xnet_online, false, "Kernel",
                    "Network play between copies of the title: sessions, peers and a LAN lobby search");
// every XNet and session call logged; the address the title is given.
REXCVAR_DEFINE_BOOL(xnet_trace, false, "Diagnostics", "Log the XNet and XSession calls of network play");
REXCVAR_DEFINE_STRING(xnet_address, "", "Kernel",
                      "The IPv4 address the title advertises (e.g. a Hamachi adapter's); empty: the first non-loopback");

REXCVAR_DEFINE_STRING(xnet_peers, "", "Kernel",
                      "Addresses FIND RACE asks for hosted sessions, comma separated; empty: broadcast (online)");

REXCVAR_DEFINE_BOOL(xnet_random_constant, false, "Kernel",
                    "XNetRandom fills every buffer with 0xBB, the old constant stub (diagnostic)");

u32 NetDll_XNetRandom_entry(u32 caller, mapped_void buffer_ptr, u32 length) {
  if (REXCVAR_GET(xnet_random_constant)) {
    std::memset(buffer_ptr, 0xBB, length);
    return 0;
  }
  std::random_device device;
  auto* bytes = static_cast<uint8_t*>(static_cast<void*>(buffer_ptr));
  for (u32 i = 0; i < length; i += 4) {
    const uint32_t value = device();
    std::memcpy(bytes + i, &value, std::min<u32>(4, length - i));
  }
  return 0;
}

u32 NetDll_WSAStartup_entry(u32 caller, u16 version, ppc_ptr_t<X_WSADATA> data_ptr) {
// TODO(benvanik): abstraction layer needed.
#if REX_PLATFORM_WIN32
  WSADATA wsaData;
  ZeroMemory(&wsaData, sizeof(WSADATA));
  int ret = WSAStartup(version, &wsaData);

  auto data_out = REX_KERNEL_MEMORY()->TranslateVirtual(data_ptr.guest_address());

  if (data_ptr) {
    data_ptr->version = wsaData.wVersion;
    data_ptr->version_high = wsaData.wHighVersion;
    std::memcpy(&data_ptr->description, wsaData.szDescription, 0x100);
    std::memcpy(&data_ptr->system_status, wsaData.szSystemStatus, 0x80);
    data_ptr->max_sockets = wsaData.iMaxSockets;
    data_ptr->max_udpdg = wsaData.iMaxUdpDg;

    // Some games (5841099F) want this value round-tripped - they'll compare if
    // it changes and bugcheck if it does.
    uint32_t vendor_ptr = memory::load_and_swap<uint32_t>(data_out + 0x190);
    memory::store_and_swap<uint32_t>(data_out + 0x190, vendor_ptr);
  }
#else
  int ret = 0;
  if (data_ptr) {
    // Guess these values!
    data_ptr->version = version;
    data_ptr->description[0] = '\0';
    data_ptr->system_status[0] = '\0';
    data_ptr->max_sockets = 100;
    data_ptr->max_udpdg = 1024;
  }
#endif

  // DEBUG
  /*
  auto xam = REX_KERNEL_STATE()->GetKernelModule<XamModule>("xam.xex");
  if (!xam->xnet()) {
    auto xnet = new XNet(REX_KERNEL_STATE());
    xnet->Initialize();

    xam->set_xnet(xnet);
  }
  */

  return ret;
}

u32 NetDll_WSACleanup_entry(u32 caller) {
  // This does nothing. Xenia needs WSA running.
  return 0;
}

u32 NetDll_WSAGetLastError_entry() {
  return XThread::GetLastError();
}

// ---- receives on the title's sockets (WSARecvFrom), immediate or pending ----
struct PendingRecv {
  uint32_t socket, buffers, count, bytes, from, from_len, overlapped;
};
std::mutex g_pending_recv_mutex;
std::vector<PendingRecv> g_pending_recv;
std::condition_variable g_pending_recv_added;  // the poller sleeps on it while nothing waits

void CompleteOverlapped(uint32_t overlapped_ptr, uint32_t bytes) {
  if (!overlapped_ptr) return;
  auto* overlapped = REX_KERNEL_MEMORY()->TranslateVirtual<XWSAOVERLAPPED*>(overlapped_ptr);
  overlapped->internal_high = bytes;
  overlapped->internal = 0;
  if (overlapped->event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(overlapped->event_handle);
    if (ev) ev->Set(0, false);
  }
}

// A receive that will never finish (its socket shut down or closed) ends as Winsock ends it: aborted, its event
// set. Before this, a game leaving a lobby waited for such a receive for good and froze (QUIT LOBBY, rejoin).
void AbortOverlapped(uint32_t overlapped_ptr) {
  if (!overlapped_ptr) return;
  auto* overlapped = REX_KERNEL_MEMORY()->TranslateVirtual<XWSAOVERLAPPED*>(overlapped_ptr);
  overlapped->internal = 0xC0000120;  // STATUS_CANCELLED: WSAGetOverlappedResult reports WSA_OPERATION_ABORTED
  overlapped->internal_high = 0;
  if (overlapped->event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(overlapped->event_handle);
    if (ev) ev->Set(0, false);
  }
}

// -1: nothing there; -2: no such socket; otherwise the bytes delivered.
int TryReceive(const PendingRecv& p) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(p.socket);
  if (!socket) return -2;
  fd_set readable;
  FD_ZERO(&readable);
  const NetSocket native = NetSocket(socket->native_handle());
  if (rex::system::tunnel::Active()) {
    sockaddr_in me{};
    NetAddrLen me_len = sizeof(me);
    getsockname(native, reinterpret_cast<sockaddr*>(&me), &me_len);
    if (!rex::system::tunnel::HasData(ntohs(me.sin_port))) return -1;
  } else {
    FD_SET(native, &readable);
    timeval zero{};
    if (select(int(native) + 1, &readable, nullptr, nullptr, &zero) <= 0) return -1;
  }
  uint8_t buffer[65536];
  N_XSOCKADDR_IN from{};
  uint32_t from_len = sizeof(from);
  const int got = socket->RecvFrom(buffer, sizeof(buffer), 0, &from, &from_len);
  if (got < 0) return -1;
  auto* memory = REX_KERNEL_MEMORY();
  // Into the title's buffers in order (a VDP socket's: the game data length, then the data).
  uint32_t at = 0;
  for (uint32_t i = 0; i < p.count && at < uint32_t(got); ++i) {
    const uint8_t* wsabuf = memory->TranslateVirtual<const uint8_t*>(p.buffers + i * 8);
    const uint32_t len = memory::load_and_swap<uint32_t>(wsabuf);
    const uint32_t ptr = memory::load_and_swap<uint32_t>(wsabuf + 4);
    const uint32_t n = std::min(len, uint32_t(got) - at);
    std::memcpy(memory->TranslateVirtual<uint8_t*>(ptr), buffer + at, n);
    at += n;
  }
  if (p.from) {
    uint8_t* f = memory->TranslateVirtual<uint8_t*>(p.from);
    memory::store_and_swap<uint16_t>(f, 2);
    memory::store_and_swap<uint16_t>(f + 2, uint16_t(from.sin_port));
    memory::store_and_swap<uint32_t>(f + 4, uint32_t(from.sin_addr));
  }
  if (p.from_len) memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(p.from_len), 16);
  if (p.bytes) memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(p.bytes), at);
  CompleteOverlapped(p.overlapped, at);
  static std::atomic<int> traced{0};
  if (REXCVAR_GET(xnet_trace) && traced++ < 40) {
    REXKRNL_INFO("XNET received {} bytes from {:08X}:{}", at, uint32_t(from.sin_addr), uint16_t(from.sin_port));
  }
  return int(at);
}

void PendingReceivePoller() {
  for (;;) {
    std::vector<PendingRecv> pending;
    {
      // nothing waiting: sleep until a receive is queued (not 1000 wake-ups a second for nothing)
      std::unique_lock lock(g_pending_recv_mutex);
      g_pending_recv_added.wait(lock, [] { return !g_pending_recv.empty(); });
      pending.swap(g_pending_recv);
    }
    std::vector<PendingRecv> still;
    for (const auto& p : pending) {
      const int got = TryReceive(p);
      if (got == -1) still.push_back(p);
      if (got == -2) AbortOverlapped(p.overlapped);  // the socket is gone: never leave its receive waiting
    }
    {
      std::lock_guard lock(g_pending_recv_mutex);
      g_pending_recv.insert(g_pending_recv.end(), still.begin(), still.end());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

// Every receive waiting on this socket ends, aborted (shutdown for receiving, or closesocket).
void AbortReceives(uint32_t socket) {
  std::vector<PendingRecv> ended;
  {
    std::lock_guard lock(g_pending_recv_mutex);
    for (auto it = g_pending_recv.begin(); it != g_pending_recv.end();) {
      if (it->socket == socket) {
        ended.push_back(*it);
        it = g_pending_recv.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (const auto& p : ended) AbortOverlapped(p.overlapped);
}

void QueueReceive(const PendingRecv& p) {
  static std::once_flag started;
  std::call_once(started, [] { std::thread(PendingReceivePoller).detach(); });
  std::lock_guard lock(g_pending_recv_mutex);
  for (auto& q : g_pending_recv) {
    if (q.overlapped == p.overlapped) {
      q = p;
      return;
    }
  }
  g_pending_recv.push_back(p);
  g_pending_recv_added.notify_one();
}

// NetDll_WSARecvFrom(caller, socket, buffers, count, bytes, flags, from, from_len, overlapped, completion): ten
// arguments, as WSASendTo's (the from-address length was missing here, so every later argument was off by one and
// the title's from_len was taken for its OVERLAPPED).
u32 NetDll_WSARecvFrom_entry(u32 caller, u32 socket, ppc_ptr_t<XWSABUF> buffers_ptr,
                             u32 buffer_count, mapped_u32 num_bytes_recv, mapped_u32 flags_ptr,
                             ppc_ptr_t<XSOCKADDR_IN> from_addr, mapped_u32 from_len,
                             ppc_ptr_t<XWSAOVERLAPPED> overlapped_ptr,
                             mapped_void completion_routine_ptr) {
  // a packet already there is delivered at once; otherwise, with an OVERLAPPED, the receive is
  // left pending (WSA_IO_PENDING) and PendingReceivePoller completes it when one arrives.
  if (!REXCVAR_GET(xnet_online)) return -1;  // no network: nothing to wait for
  PendingRecv pending{socket, buffers_ptr.guest_address(), buffer_count, num_bytes_recv.guest_address(),
                         from_addr.guest_address(), from_len.guest_address(), overlapped_ptr.guest_address()};
  if (!REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket)) {
    XThread::SetLastError(0x2736);  // WSAENOTSOCK
    return -1;
  }
  if (!overlapped_ptr) {
    const int got = TryReceive(pending);
    if (got >= 0) return 0;
    XThread::SetLastError(10035);  // WSAEWOULDBLOCK
    return -1;
  }
  // As Winsock: posting a receive resets its event. It always completes by one path, the poller, so a packet is
  // never handled twice (at the call and again when its event is seen).
  overlapped_ptr->internal = 0x103;  // STATUS_PENDING: what "not finished" reads as in an OVERLAPPED
  overlapped_ptr->internal_high = 0;
  if (overlapped_ptr->event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(overlapped_ptr->event_handle);
    if (ev) ev->Reset();
  }
  // The title's "bytes received" pointer is a local of the call that has returned by the time this completes: the
  // count goes in the OVERLAPPED (WSAGetOverlappedResult reads it there), as Winsock does.
  pending.bytes = 0;
  QueueReceive(pending);
  XThread::SetLastError(997);  // WSA_IO_PENDING
  return -1;
}

// If the socket is a VDP socket, buffer 0 is the game data length, and buffer 1
// is the unencrypted game data.
u32 NetDll_WSASendTo_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XWSABUF> buffers,
                           u32 num_buffers, mapped_u32 num_bytes_sent, u32 flags,
                           ppc_ptr_t<XSOCKADDR_IN> to_ptr, u32 to_len,
                           ppc_ptr_t<XWSAOVERLAPPED> overlapped, mapped_void completion_routine) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  // Our sockets implementation doesn't support multiple buffers, so we need
  // to combine the buffers the game has given us!
  std::vector<uint8_t> combined_buffer_mem;
  uint32_t combined_buffer_size = 0;
  uint32_t combined_buffer_offset = 0;
  for (uint32_t i = 0; i < num_buffers; i++) {
    combined_buffer_size += buffers[i].len;
    combined_buffer_mem.resize(combined_buffer_size);
    uint8_t* combined_buffer = combined_buffer_mem.data();

    std::memcpy(combined_buffer + combined_buffer_offset,
                REX_KERNEL_MEMORY()->TranslateVirtual(buffers[i].buf_ptr), buffers[i].len);
    combined_buffer_offset += buffers[i].len;
  }

  N_XSOCKADDR_IN native_to(to_ptr);
  const int sent = socket->SendTo(combined_buffer_mem.data(), combined_buffer_size, flags, &native_to, to_len);
  // the bytes sent, and an OVERLAPPED completed at once.
  static std::atomic<int> traced{0};
  if (REXCVAR_GET(xnet_trace) && traced++ < 40) {
    REXKRNL_INFO("XNET WSASendTo {:08X}:{} {} bytes -> {}", uint32_t(native_to.sin_addr),
                 uint16_t(native_to.sin_port), combined_buffer_size, sent);
  }
  if (sent < 0) return -1;
  if (num_bytes_sent) *num_bytes_sent = uint32_t(sent);
  if (overlapped) CompleteOverlapped(overlapped.guest_address(), uint32_t(sent));
  return 0;
}

// WSAGetOverlappedResult(socket, overlapped, bytes, wait, flags).
u32 NetDll_WSAGetOverlappedResult_entry(u32 caller, u32 socket, ppc_ptr_t<XWSAOVERLAPPED> overlapped,
                                        mapped_u32 bytes, u32 wait, mapped_u32 flags) {
  if (!overlapped) return 0;
  if (overlapped->internal == 0x103) {  // STATUS_PENDING
    if (!wait || !overlapped->event_handle) {
      XThread::SetLastError(996);  // WSA_IO_INCOMPLETE
      return 0;
    }
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(overlapped->event_handle);
    if (ev) ev->Wait(0, 0, true, nullptr);
  }
  if (bytes) *bytes = overlapped->internal_high;
  if (flags) *flags = 0;
  if (overlapped->internal != 0 && overlapped->internal != 0x103) {
    XThread::SetLastError(995);  // WSA_OPERATION_ABORTED: the socket was shut down or closed
    return 0;
  }
  return 1;
}

// the socket's real address (the title asks after binding its port).
u32 NetDll_getsockname_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR_IN> name, mapped_u32 name_len) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket || !name) {
    XThread::SetLastError(0x2736);
    return -1;
  }
  sockaddr_in native{};
  NetAddrLen len = sizeof(native);
  if (getsockname(NetSocket(socket->native_handle()), reinterpret_cast<sockaddr*>(&native), &len) != 0) return -1;
  name->sin_family = 2;
  name->sin_port = ntohs(native.sin_port);
  name->sin_addr = ntohl(rex::system::tunnel::Active() ? rex::system::tunnel::Address() : native.sin_addr.s_addr);
  if (name_len) *name_len = 16;
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET getsockname -> {}:{}", inet_ntoa(native.sin_addr), ntohs(native.sin_port));
  return 0;
}

// getsockopt on the real socket, an int answer.
u32 NetDll_getsockopt_entry(u32 caller, u32 socket_handle, u32 level, u32 option, mapped_u32 value, mapped_u32 value_len) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    XThread::SetLastError(0x2736);
    return -1;
  }
  int native = 0;
  NetAddrLen len = sizeof(native);
  if (getsockopt(NetSocket(socket->native_handle()), int(level), int(option), reinterpret_cast<char*>(&native), &len) != 0) {
    native = 0;
  }
  if (value) *value = uint32_t(native);
  if (value_len) *value_len = 4;
  return 0;
}

u32 NetDll_WSAWaitForMultipleEvents_entry(u32 num_events, mapped_u32 events, u32 wait_all,
                                          u32 timeout, u32 alertable) {
  if (num_events > 64) {
    XThread::SetLastError(87);  // ERROR_INVALID_PARAMETER
    return ~0u;
  }

  uint64_t timeout_wait = (uint64_t)timeout;

  X_STATUS result = 0;
  do {
    result = xboxkrnl::xeNtWaitForMultipleObjectsEx(num_events, events, wait_all, 1, alertable,
                                                    timeout != -1 ? &timeout_wait : nullptr);
  } while (result == X_STATUS_ALERTED);

  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return ~0u;
  }
  return 0;
}

u32 NetDll_WSACreateEvent_entry() {
  XEvent* ev = new XEvent(REX_KERNEL_STATE());
  ev->Initialize(true, false);
  return ev->handle();
}

u32 NetDll_WSACloseEvent_entry(u32 event_handle) {
  X_STATUS result = REX_KERNEL_OBJECTS()->ReleaseHandle(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}

u32 NetDll_WSAResetEvent_entry(u32 event_handle) {
  X_STATUS result = xboxkrnl::xeNtClearEvent(event_handle);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}

u32 NetDll_WSASetEvent_entry(u32 event_handle) {
  X_STATUS result = xboxkrnl::xeNtSetEvent(event_handle, nullptr);
  if (XFAILED(result)) {
    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return 0;
  }
  return 1;
}

struct XnAddrStatus {
  // Address acquisition is not yet complete
  static const uint32_t XNET_GET_XNADDR_PENDING = 0x00000000;
  // XNet is uninitialized or no debugger found
  static const uint32_t XNET_GET_XNADDR_NONE = 0x00000001;
  // Host has ethernet address (no IP address)
  static const uint32_t XNET_GET_XNADDR_ETHERNET = 0x00000002;
  // Host has statically assigned IP address
  static const uint32_t XNET_GET_XNADDR_STATIC = 0x00000004;
  // Host has DHCP assigned IP address
  static const uint32_t XNET_GET_XNADDR_DHCP = 0x00000008;
  // Host has PPPoE assigned IP address
  static const uint32_t XNET_GET_XNADDR_PPPOE = 0x00000010;
  // Host has one or more gateways configured
  static const uint32_t XNET_GET_XNADDR_GATEWAY = 0x00000020;
  // Host has one or more DNS servers configured
  static const uint32_t XNET_GET_XNADDR_DNS = 0x00000040;
  // Host is currently connected to online service
  static const uint32_t XNET_GET_XNADDR_ONLINE = 0x00000080;
  // Network configuration requires troubleshooting
  static const uint32_t XNET_GET_XNADDR_TROUBLESHOOT = 0x00008000;
};

// this PC's IPv4 address (network order), xnet_address or the first non-loopback one.
static in_addr LookUpNativeAddress(const std::string& wanted) {
  in_addr address{};
  address.s_addr = htonl(INADDR_LOOPBACK);
  if (!wanted.empty()) {
    if (inet_pton(AF_INET, wanted.c_str(), &address) == 1) return address;
  }
  char host[256] = {};
  if (gethostname(host, sizeof(host)) != 0) return address;
  addrinfo hints{};
  hints.ai_family = AF_INET;
  addrinfo* found = nullptr;
  if (getaddrinfo(host, nullptr, &hints, &found) != 0) return address;
  for (addrinfo* it = found; it; it = it->ai_next) {
    const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(it->ai_addr);
    if ((ntohl(ipv4->sin_addr.s_addr) >> 24) != 127) {
      address = ipv4->sin_addr;
      break;
    }
  }
  freeaddrinfo(found);
  return address;
}

// This PC's address (xnet_address, else the first non-loopback one of its name). Asked for every player id: the
// name lookup behind it can block, so one answer serves for 5 s (a new xnet_address at once).
in_addr NativeAddress() {
  static std::mutex mutex;
  static std::string for_wanted;
  static std::chrono::steady_clock::time_point at{};
  static in_addr cached{};
  const std::string wanted = REXCVAR_GET(xnet_address);
  std::lock_guard lock(mutex);
  const auto now = std::chrono::steady_clock::now();
  if (at == std::chrono::steady_clock::time_point{} || wanted != for_wanted || now - at >= std::chrono::seconds(5)) {
    cached = LookUpNativeAddress(wanted);
    for_wanted = wanted;
    at = now;
  }
  return cached;
}

// The address this player has in the game: the relay's virtual one when playing through it.
in_addr LocalAddress() {
  if (REXCVAR_GET(xnet_online) && rex::system::tunnel::Start()) {
    in_addr address{};
    address.s_addr = rex::system::tunnel::Address();
    return address;
  }
  return NativeAddress();
}

// an XNADDR for this PC, as if online; abEnet and abOnline made from its address (stable per address).
void FillXnAddrFor(XNADDR* addr_ptr, in_addr local) {
  addr_ptr->ina = local;
  addr_ptr->inaOnline = local;
  addr_ptr->wPortOnline = 3074;
  const auto* ip = reinterpret_cast<const uint8_t*>(&local.s_addr);
  const uint8_t enet[6] = {0x00, 0x22, 0x48, ip[1], ip[2], ip[3]};
  std::memcpy(addr_ptr->abEnet, enet, 6);
  for (int i = 0; i < 20; ++i) addr_ptr->abOnline[i] = uint8_t(ip[i % 4] ^ (0x5A + i));
  if (REXCVAR_GET(xnet_trace)) {
    REXKRNL_INFO("XNET XNADDR -> {}.{}.{}.{}", ip[0], ip[1], ip[2], ip[3]);
  }
}

void FillOwnXnAddr(XNADDR* addr_ptr) { FillXnAddrFor(addr_ptr, LocalAddress()); }

// This player's ID in a session: made from the PC's name and its network address (two copies on one PC have two
// addresses), in the form of an online XUID. Saves stay under the profile's own.
uint64_t OnlinePlayerId() {
  char host[256] = {};
  gethostname(host, sizeof(host));
  uint64_t hash = 0xCBF29CE484222325ull;  // FNV-1a
  const auto mix = [&hash](const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) hash = (hash ^ p[i]) * 0x100000001B3ull;
  };
  mix(host, std::strlen(host));
  const in_addr address = LocalAddress();
  mix(&address, sizeof(address));
  return 0x0009000000000000ull | (hash & 0x0000FFFFFFFFFFFFull);
}

// a new XNKID (8 bytes, an online peer's) and XNKEY (16); either may be null.
extern std::atomic<bool> g_online_started;  // xam_user.cpp
void CreateXnKey(uint8_t* id, uint8_t* key) {
  if (REXCVAR_GET(xnet_online)) g_online_started = true;
  static std::mt19937_64 random{std::random_device{}()};
  if (id) {
    for (int i = 0; i < 8; ++i) id[i] = uint8_t(random());
    id[0] = uint8_t((id[0] & 0x0F) | 0x80);  // XNET_XNKID_ONLINE_PEER
  }
  if (key) {
    for (int i = 0; i < 16; ++i) key[i] = uint8_t(random());
  }
}

// a host's XSESSION_INFO (XNKID 8, host XNADDR 36, XNKEY 16).
void FillHostSessionInfo(uint8_t* info) {
  CreateXnKey(info, info + 44);
  FillOwnXnAddr(reinterpret_cast<XNADDR*>(info + 8));
}

// A datagram socket for the lobby's own messages: a real one, or a port of the relay's tunnel.
struct LobbySocket {
  NetSocket s = kNoSocket;
  uint16_t port = 0;
  bool tunneled = false;

  bool Open(uint16_t bind_port, in_addr address, bool broadcast) {
    tunneled = rex::system::tunnel::Active();
    if (tunneled) {
      port = bind_port ? bind_port : rex::system::tunnel::EphemeralPort();
      return true;
    }
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kNoSocket) return false;
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(bind_port);
    at.sin_addr = address;
    if (bind(s, reinterpret_cast<sockaddr*>(&at), sizeof(at)) != 0) {
      rex::net::socket_close(s);
      s = kNoSocket;
      return false;
    }
    if (broadcast) {
      int yes = 1;
      setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
    }
    return true;
  }

  void SendTo(in_addr to, uint16_t to_port, const void* data, int size) {
    if (tunneled) {
      rex::system::tunnel::Send(port, to.s_addr, to_port, data, size_t(size));
      return;
    }
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(to_port);
    target.sin_addr = to;
    sendto(s, static_cast<const char*>(data), size, 0, reinterpret_cast<sockaddr*>(&target), sizeof(target));
  }

  // The size received, or -1 after timeout_ms (negative: wait on).
  int Receive(char* buffer, int capacity, sockaddr_in* from, int timeout_ms) {
    if (tunneled) {
      const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
      for (;;) {
        uint32_t ip = 0;
        uint16_t from_port = 0;
        const int got = rex::system::tunnel::Receive(port, buffer, size_t(capacity), &ip, &from_port);
        if (got >= 0) {
          *from = {};
          from->sin_family = AF_INET;
          from->sin_addr.s_addr = ip;
          from->sin_port = htons(from_port);
          return got;
        }
        if (timeout_ms >= 0 && std::chrono::steady_clock::now() >= end) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    }
    if (timeout_ms >= 0) SetReceiveTimeout(s, uint32_t(timeout_ms));
    NetAddrLen from_len = sizeof(*from);
    return recvfrom(s, buffer, capacity, 0, reinterpret_cast<sockaddr*>(from), &from_len);
  }

  void Close() {
    if (s != kNoSocket) rex::net::socket_close(s);
    s = kNoSocket;
  }
};

// ---- the lobby beacon. A copy hosting a session answers "REXLOBBY?" on UDP 3076 (its own
// address) with "REXLOBBY!", its XSESSION_INFO (60 bytes) and four slot counts (big-endian u32). FIND RACE asks
// xnet_peers, or broadcasts. Every XNADDR seen is kept, for XNetInAddrToXnAddr.
constexpr uint16_t kLobbyPort = 3076;
struct OnlineLobby {
  std::mutex mutex;
  bool hosting = false;
  uint8_t info[60] = {};
  uint32_t slots[4] = {};  // open public, open private, filled public, filled private
  std::map<uint32_t, XNADDR> known;  // by IPv4 (network order)
  std::vector<uint8_t> qos_data;     // what XNetQosListen set: a QoS probe's answer
  std::map<uint32_t, uint32_t> contexts;                 // XUserSetContext: id -> value
  std::map<uint32_t, std::vector<uint8_t>> properties;  // XUserSetProperty: id -> value (big-endian, <= 8 bytes)
  std::thread listener;
  bool started = false;
};
OnlineLobby& Lobby() {
  static OnlineLobby lobby;
  return lobby;
}

void RememberXnAddr(const XNADDR& addr) {
  std::lock_guard lock(Lobby().mutex);
  Lobby().known[addr.ina.s_addr] = addr;
}

void ServeLobbyBeacon(LobbySocket& d, uint32_t generation);

// Opens the beacon again whenever the player's connection changes.
void LobbyBeacon() {
  for (;;) {
    if (!REXCVAR_GET(xnet_online)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      continue;
    }
    const uint32_t generation = rex::system::tunnel::Generation();
    LobbySocket d;
    const in_addr address = LocalAddress();
    if (!d.Open(kLobbyPort, address, false)) {
      REXKRNL_WARN("XNET lobby beacon: could not bind {}:{}", inet_ntoa(address), kLobbyPort);
      std::this_thread::sleep_for(std::chrono::seconds(1));
      continue;
    }
    REXKRNL_INFO("XNET lobby beacon listening on {}:{}", inet_ntoa(address), kLobbyPort);
    ServeLobbyBeacon(d, generation);
    d.Close();
  }
}

void ServeLobbyBeacon(LobbySocket& d, uint32_t generation) {
  while (REXCVAR_GET(xnet_online) && rex::system::tunnel::Generation() == generation) {
    char buffer[64];
    sockaddr_in from{};
    const int got = d.Receive(buffer, sizeof(buffer), &from, 250);
    if (got >= 7 && std::memcmp(buffer, "REXQOS?", 7) == 0) {
      std::vector<uint8_t> reply = {'R', 'E', 'X', 'Q', 'O', 'S', '!'};
      {
        std::lock_guard lock(Lobby().mutex);
        reply.insert(reply.end(), Lobby().qos_data.begin(), Lobby().qos_data.end());
      }
      d.SendTo(from.sin_addr, ntohs(from.sin_port), reply.data(), int(reply.size()));
      if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET QoS probe answered for {}", inet_ntoa(from.sin_addr));
      continue;
    }
    if (got < 9 || std::memcmp(buffer, "REXLOBBY?", 9) != 0) continue;
    // "REXLOBBY!", XSESSION_INFO (60), four slot counts (16), u16 contexts, u16 properties, contexts (id, value),
    // properties (id, size, 8 value bytes); numbers big-endian.
    std::vector<uint8_t> reply(9 + 60 + 16 + 4);
    {
      std::lock_guard lock(Lobby().mutex);
      if (!Lobby().hosting) continue;
      std::memcpy(reply.data(), "REXLOBBY!", 9);
      std::memcpy(reply.data() + 9, Lobby().info, 60);
      const auto put32 = [](uint8_t* at, uint32_t v) { v = htonl(v); std::memcpy(at, &v, 4); };
      for (int i = 0; i < 4; ++i) put32(reply.data() + 69 + i * 4, Lobby().slots[i]);
      const uint16_t nc = htons(uint16_t(Lobby().contexts.size())), np = htons(uint16_t(Lobby().properties.size()));
      std::memcpy(reply.data() + 85, &nc, 2);
      std::memcpy(reply.data() + 87, &np, 2);
      for (const auto& [id, value] : Lobby().contexts) {
        uint8_t c[8];
        put32(c, id);
        put32(c + 4, value);
        reply.insert(reply.end(), c, c + 8);
      }
      for (const auto& [id, value] : Lobby().properties) {
        uint8_t p[16] = {};
        put32(p, id);
        put32(p + 4, uint32_t(value.size()));
        std::memcpy(p + 8, value.data(), std::min<size_t>(value.size(), 8));
        reply.insert(reply.end(), p, p + 16);
      }
    }
    d.SendTo(from.sin_addr, ntohs(from.sin_port), reply.data(), int(reply.size()));
    if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET lobby beacon: answered {}", inet_ntoa(from.sin_addr));
  }
}

void StartLobbyBeacon() {
  std::lock_guard lock(Lobby().mutex);
  if (Lobby().started) return;
  Lobby().started = true;
  Lobby().listener = std::thread(LobbyBeacon);
  Lobby().listener.detach();
}

void NoteSessionContext(uint32_t id, uint32_t value) {
  if (!REXCVAR_GET(xnet_online)) return;
  std::lock_guard lock(Lobby().mutex);
  Lobby().contexts[id] = value;
}
void NoteSessionProperty(uint32_t id, const uint8_t* value, uint32_t size) {
  if (!REXCVAR_GET(xnet_online) || !value || !size || size > 8) return;  // numbers only (no strings, no blobs)
  std::lock_guard lock(Lobby().mutex);
  Lobby().properties[id].assign(value, value + size);
}

void SetHostedSession(const uint8_t* info, uint32_t open_public, uint32_t open_private) {
  if (!REXCVAR_GET(xnet_online)) return;
  StartLobbyBeacon();
  std::lock_guard lock(Lobby().mutex);
  if (!info) {
    Lobby().hosting = false;
    return;
  }
  Lobby().hosting = true;
  std::memcpy(Lobby().info, info, 60);
  Lobby().slots[0] = open_public ? open_public - 1 : 0;
  Lobby().slots[1] = open_private;
  Lobby().slots[2] = open_public ? 1 : 0;
  Lobby().slots[3] = 0;
}

REXCVAR_DEFINE_INT32(xnet_qos_rtt_ms, 15, "Kernel", "Network play: the ping a QoS lookup reports (-1: the measured one)");

// A QoS probe of a host: its beacon's answer (the data its XNetQosListen set), or nullopt.
// One host's QoS answer: up to 3 tries, none past `deadline` (the whole lookup's budget).
std::optional<std::vector<uint8_t>> QosProbe(in_addr host, uint32_t* rtt_ms,
                                             std::chrono::steady_clock::time_point deadline) {
  LobbySocket d;
  if (!d.Open(0, LocalAddress(), false)) return std::nullopt;
  std::optional<std::vector<uint8_t>> data;
  for (int attempt = 0; attempt < 3 && !data; ++attempt) {
    const auto sent = std::chrono::steady_clock::now();
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - sent).count();
    if (left <= 0) break;
    d.SendTo(host, kLobbyPort, "REXQOS?", 7);
    char buffer[2048];
    sockaddr_in from{};
    // Through a relay the answer crosses the internet twice.
    const int got = d.Receive(buffer, sizeof(buffer), &from, int(std::min<long long>(left, d.tunneled ? 1200 : 300)));
    if (got >= 7 && std::memcmp(buffer, "REXQOS!", 7) == 0) {
      data.emplace(buffer + 7, buffer + got);
      *rtt_ms = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - sent).count());
    }
  }
  d.Close();
  return data;
}

// Sessions hosted by others: each reply's 60-byte XSESSION_INFO and its four slot counts.
std::vector<std::vector<uint8_t>> SearchLobbies(size_t max_results) {
  if (!REXCVAR_GET(xnet_online)) return {};
  StartLobbyBeacon();
  std::vector<std::vector<uint8_t>> found;
  const in_addr self = LocalAddress();
  LobbySocket d;
  if (!d.Open(0, self, true)) return found;
  std::vector<in_addr> targets;
  const std::string peers = REXCVAR_GET(xnet_peers);
  for (size_t at_char = 0; at_char < peers.size();) {
    const size_t end = std::min(peers.find(',', at_char), peers.size());
    std::string one = peers.substr(at_char, end - at_char);
    one.erase(0, one.find_first_not_of(' '));
    in_addr a{};
    if (inet_pton(AF_INET, one.c_str(), &a) == 1) targets.push_back(a);
    at_char = end + 1;
  }
  targets.push_back(in_addr{.s_addr = INADDR_BROADCAST});  // the saved peers, and whoever is on this network
  for (const in_addr& target : targets) {
    if (target.s_addr == self.s_addr) continue;
    d.SendTo(target, kLobbyPort, "REXLOBBY?", 9);
  }
  std::set<uint32_t> answered;
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(d.tunneled ? 2500 : 700);
  while (std::chrono::steady_clock::now() < until && found.size() < max_results) {
    char buffer[2048];
    sockaddr_in from{};
    const int got = d.Receive(buffer, sizeof(buffer), &from, 150);
    if (got < 9 + 80 || std::memcmp(buffer, "REXLOBBY!", 9) != 0) continue;
    if (from.sin_addr.s_addr == self.s_addr) continue;
    if (!answered.insert(from.sin_addr.s_addr).second) continue;  // a host reached both ways
    std::vector<uint8_t> entry(buffer + 9, buffer + got);
    found.push_back(entry);
    RememberXnAddr(*reinterpret_cast<const XNADDR*>(entry.data() + 8));
    if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET session search: one at {}", inet_ntoa(from.sin_addr));
  }
  d.Close();
  return found;
}

u32 NetDll_XNetGetTitleXnAddr_entry(u32 caller, ppc_ptr_t<XNADDR> addr_ptr) {
  if (REXCVAR_GET(xnet_online)) {
    FillOwnXnAddr(addr_ptr);
    // STATIC | ETHERNET | GATEWAY | DNS | ONLINE
    return 0x04 | 0x02 | 0x20 | 0x40 | 0x80;
  }
  // Just return a loopback address atm.
  addr_ptr->ina.s_addr = htonl(INADDR_LOOPBACK);
  addr_ptr->inaOnline.s_addr = 0;
  addr_ptr->wPortOnline = 0;

  // TODO(gibbed): A proper mac address.
  // RakNet's 360 version appears to depend on abEnet to create "random" 64-bit
  // numbers. A zero value will cause RakPeer::Startup to fail. This causes
  // 58411436 to crash on startup.
  // The 360-specific code is scrubbed from the RakNet repo, but there's still
  // traces of what it's doing which match the game code.
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L382
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4527
  // https://github.com/facebookarchive/RakNet/blob/master/Source/RakPeer.cpp#L4467
  // "Mac address is a poor solution because you can't have multiple connections
  // from the same system"
  std::memset(addr_ptr->abEnet, 0xCC, 6);

  std::memset(addr_ptr->abOnline, 0, 20);

  return XnAddrStatus::XNET_GET_XNADDR_STATIC;
}

u32 NetDll_XNetGetDebugXnAddr_entry(u32 caller, ppc_ptr_t<XNADDR> addr_ptr) {
  addr_ptr.Zero();

  // XNET_GET_XNADDR_NONE causes caller to gracefully return.
  return XnAddrStatus::XNET_GET_XNADDR_NONE;
}

u32 NetDll_XNetXnAddrToMachineId_entry(u32 caller, ppc_ptr_t<XNADDR> addr_ptr, mapped_u32 id_ptr) {
  // Tell the caller we're not signed in to live (non-zero ret)
  return 1;
}

void NetDll_XNetInAddrToString_entry(u32 caller, u32 in_addr, mapped_string string_out,
                                     u32 string_size) {
  rex::string::copy_truncating(string_out, "666.666.666.666", string_size);
}

// This converts a XNet address to an IN_ADDR. The IN_ADDR is used for
// subsequent socket calls (like a handle to a XNet address)
u32 NetDll_XNetXnAddrToInAddr_entry(u32 caller, ppc_ptr_t<XNADDR> xn_addr, mapped_void xid,
                                    mapped_void in_addr) {
  // the peer's IP is in its XNADDR.
  if (!REXCVAR_GET(xnet_online) || !xn_addr || !in_addr) return 1;
  RememberXnAddr(*xn_addr);
  std::memcpy(static_cast<void*>(in_addr), &xn_addr->ina, 4);
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetXnAddrToInAddr -> {}", inet_ntoa(xn_addr->ina));
  return 0;
}

// Does the reverse of the above.
// FIXME: Arguments may not be correct.
// XNetInAddrToXnAddr(caller, IN_ADDR ina, XNADDR*, XNKID*): the address is passed by value, in its register as the
// bytes on the wire (7F000001 is 127.0.0.1); 0100007F is the title's way of asking for its own.
u32 NetDll_XNetInAddrToXnAddr_entry(u32 caller, u32 ina_value, ppc_ptr_t<XNADDR> xn_addr, mapped_void xid) {
  // an XNADDR seen before (a session's host, a peer), or this PC's own.
  if (!REXCVAR_GET(xnet_online)) return 1;
  const uint32_t ina = htonl(ina_value);
  if (ina_value == 0x0100007F || ina == LocalAddress().s_addr) {
    if (xn_addr) FillOwnXnAddr(xn_addr);
    if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetInAddrToXnAddr({:08X}) -> this copy", ina_value);
    return 0;
  }
  {
    std::lock_guard lock(Lobby().mutex);
    const auto found = Lobby().known.find(ina);
    if (found != Lobby().known.end()) {
      if (xn_addr) *xn_addr = found->second;
      if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetInAddrToXnAddr({:08X}) -> known", ina_value);
      return 0;
    }
  }
  // A peer not seen yet (a host hearing a joiner for the first time): an XNADDR is made from its IP alone, so this
  // is the one that copy gives itself.
  in_addr peer{};
  peer.s_addr = ina;
  XNADDR made{};
  FillXnAddrFor(&made, peer);
  RememberXnAddr(made);
  if (xn_addr) *xn_addr = made;
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetInAddrToXnAddr({:08X}) -> made from its address", ina_value);
  return 0;
}

// https://www.google.com/patents/WO2008112448A1?cl=en
// Reserves a port for use by system link
u32 NetDll_XNetSetSystemLinkPort_entry(u32 caller, u32 port) {
  return 1;
}

// https://github.com/ILOVEPIE/Cxbx-Reloaded/blob/master/src/CxbxKrnl/EmuXOnline.h#L39
struct XEthernetStatus {
  static const uint32_t XNET_ETHERNET_LINK_ACTIVE = 0x01;
  static const uint32_t XNET_ETHERNET_LINK_100MBPS = 0x02;
  static const uint32_t XNET_ETHERNET_LINK_10MBPS = 0x04;
  static const uint32_t XNET_ETHERNET_LINK_FULL_DUPLEX = 0x08;
  static const uint32_t XNET_ETHERNET_LINK_HALF_DUPLEX = 0x10;
};

u32 NetDll_XNetGetEthernetLinkStatus_entry(u32 caller) {
  // ACTIVE | 100MBPS | FULL_DUPLEX.
  return REXCVAR_GET(xnet_online) ? 0x01 | 0x02 | 0x08 : 0;
}

// a peer is always reachable (CONNECTED).
// XNetConnect(ina) and XNetRegisterKey(xnkid, xnkey): nothing to do, done.
u32 NetDll_XNetConnect_entry(u32 caller, u32 a) {
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetConnect({:08X}) -> 0", a);
  return 0;
}
// Title services (LSP: the publisher's own servers, e.g. Turn 10's): the title id and a machine id, and the
// service address the title asks for, logged, so the title's next step can be seen; nothing answers there yet.
u32 XNetLogonGetTitleID_entry() {
  auto module = REX_KERNEL_STATE()->GetExecutableModule();
  const uint32_t id = REXCVAR_GET(xnet_online) && module ? module->title_id() : 0;
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetLogonGetTitleID -> {:08X}", id);
  return id;
}
u32 XNetLogonGetMachineID_entry(u32 id_ptr) {
  if (!REXCVAR_GET(xnet_online) || !id_ptr) return 0x80070015;  // ERROR_NOT_READY: not signed in to a service
  uint8_t* const p = REX_KERNEL_STATE()->memory()->TranslateVirtual<uint8_t*>(id_ptr);
  memory::store_and_swap<uint64_t>(p, 0xFA00000000000001ULL);  // a machine id of the form the console uses
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetLogonGetMachineID -> FA00000000000001");
  return 0;
}
u32 NetDll_XNetServerToInAddr_entry(u32 caller, u32 ina, u32 service_id, u32 out_ptr) {
  if (out_ptr) {
    uint8_t* const p = REX_KERNEL_STATE()->memory()->TranslateVirtual<uint8_t*>(out_ptr);
    memory::store_and_swap<uint32_t>(p, ina);  // the server's address as given (the stand-in, 10.77.254.1)
  }
  REXKRNL_INFO("XNET XNetServerToInAddr({:08X}, service {:08X}) -> {:08X}", ina, service_id, ina);
  return 0;
}
u32 NetDll_XNetRegisterKey_entry(u32 caller, u32 a, u32 b) {
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetRegisterKey -> 0");
  return 0;
}

u32 NetDll_XNetGetConnectStatus_entry(u32 caller, u32 ina) {
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetGetConnectStatus({:08X}) -> CONNECTED", ina);
  return REXCVAR_GET(xnet_online) ? 2 : 0;
}

// a new key pair: XNKID (8 bytes, an online peer's) and XNKEY (16).
u32 NetDll_XNetCreateKey_entry(u32 caller, mapped_void xnkid, mapped_void xnkey) {
  CreateXnKey(reinterpret_cast<uint8_t*>(static_cast<void*>(xnkid)), reinterpret_cast<uint8_t*>(static_cast<void*>(xnkey)));
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetCreateKey -> made");
  return 0;
}

u32 NetDll_XNetDnsLookup_entry(u32 caller, mapped_string host, u32 event_handle, mapped_u32 pdns) {
  // TODO(gibbed): actually implement this
  if (pdns) {
    auto dns_guest = REX_KERNEL_MEMORY()->SystemHeapAlloc(sizeof(XNDNS));
    auto dns = REX_KERNEL_MEMORY()->TranslateVirtual<XNDNS*>(dns_guest);
    dns->status = 1;  // non-zero = error
    *pdns = dns_guest;
  }
  if (event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}

u32 NetDll_XNetDnsRelease_entry(u32 caller, ppc_ptr_t<XNDNS> dns) {
  if (!dns) {
    return X_STATUS_INVALID_PARAMETER;
  }
  REX_KERNEL_MEMORY()->SystemHeapFree(dns.guest_address());
  return 0;
}

u32 NetDll_XNetQosServiceLookup_entry(u32 caller, u32 flags, u32 event_handle, mapped_u32 pqos) {
  // Set pqos as some games will try accessing it despite non-successful result
  if (pqos) {
    auto qos_guest = REX_KERNEL_MEMORY()->SystemHeapAlloc(sizeof(XNQOS));
    auto qos = REX_KERNEL_MEMORY()->TranslateVirtual<XNQOS*>(qos_guest);
    qos->count = qos->count_pending = 0;
    *pqos = qos_guest;
  }
  if (event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
    assert_not_null(ev);
    ev->Set(0, false);
  }
  return 0;
}

// XNetQosLookup(cxna, apxna, apxnkid, apxnkey, cina, aina, adwServiceId, cProbes, dwBitsPerSec,
// dwFlags, hEvent, ppxnqos): each host probed through its lobby beacon. One block (released by XNetQosRelease):
// XNQOS, an XNQOSINFO per host, then each host's data.
u32 NetDll_XNetQosLookup_entry(u32 caller, u32 cxna, u32 apxna, u32 apxnkid, u32 apxnkey, u32 cina, u32 aina,
                               u32 service_ids, u32 probes, u32 bits_per_sec, u32 flags, u32 event_handle,
                               mapped_u32 ppxnqos) {
  auto* memory = REX_KERNEL_MEMORY();
  std::vector<std::optional<std::vector<uint8_t>>> answers;
  std::vector<uint32_t> rtts;
  if (!REXCVAR_GET(xnet_online)) cxna = 0;  // no network: an answer with no hosts
  // the title waits on this call: all its hosts together get 4 s (a host with no answer by then shows none)
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  for (uint32_t i = 0; i < cxna; ++i) {
    const uint32_t xna_ptr = memory::load_and_swap<uint32_t>(memory->TranslateVirtual(apxna + i * 4));
    if (!xna_ptr) {
      answers.emplace_back();
      rtts.push_back(0);
      continue;
    }
    const XNADDR* xna = memory->TranslateVirtual<const XNADDR*>(xna_ptr);
    RememberXnAddr(*xna);
    uint32_t rtt = 0;
    answers.push_back(QosProbe(xna->ina, &rtt, deadline));
    rtts.push_back(rtt);
    if (REXCVAR_GET(xnet_trace)) {
      REXKRNL_INFO("XNET XNetQosLookup {} -> {}", inet_ntoa(xna->ina),
                   answers.back() ? fmt::format("{} bytes", answers.back()->size()) : std::string("no answer"));
    }
  }
  const uint32_t count = std::max<uint32_t>(cxna, 1);
  size_t size = 8 + count * sizeof(XNQOSINFO);
  for (const auto& a : answers) size += a ? a->size() : 0;
  const uint32_t block = memory->SystemHeapAlloc(uint32_t(size));
  uint8_t* base = memory->TranslateVirtual<uint8_t*>(block);
  std::memset(base, 0, size);
  auto* qos = reinterpret_cast<XNQOS*>(base);
  qos->count = cxna;
  qos->count_pending = 0;
  uint32_t data_at = block + 8 + count * sizeof(XNQOSINFO);
  for (uint32_t i = 0; i < cxna; ++i) {
    XNQOSINFO& info = qos->info[i];
    if (!answers[i]) {
      info.flags = 0x01;  // COMPLETE, not contacted
      continue;
    }
    info.flags = 0x01 | 0x02 | (answers[i]->empty() ? 0 : 0x08);  // COMPLETE | TARGET_CONTACTED | DATA_RECEIVED
    info.probes_xmit = probes ? probes : 4;
    info.probes_recv = probes ? probes : 4;
    info.data_len = uint16_t(answers[i]->size());
    info.data_ptr = answers[i]->empty() ? 0 : data_at;
    // What the probe really took, unless a test asks the title to be told something else.
    const int reported = REXCVAR_GET(xnet_qos_rtt_ms);
    info.rtt_min_in_msecs = uint16_t(reported >= 0 ? reported : std::clamp<uint32_t>(rtts[i], 1, 65535));
    info.rtt_med_in_msecs = info.rtt_min_in_msecs;
    info.up_bits_per_sec = 10000000;
    info.down_bits_per_sec = 10000000;
    if (!answers[i]->empty()) {
      std::memcpy(memory->TranslateVirtual<uint8_t*>(data_at), answers[i]->data(), answers[i]->size());
      data_at += uint32_t(answers[i]->size());
    }
  }
  *ppxnqos = block;
  if (event_handle) {
    auto ev = REX_KERNEL_OBJECTS()->LookupObject<XEvent>(event_handle);
    if (ev) ev->Set(0, false);
  }
  return 0;
}

u32 NetDll_XNetQosRelease_entry(u32 caller, ppc_ptr_t<XNQOS> qos) {
  if (!qos) {
    return X_STATUS_INVALID_PARAMETER;
  }
  REX_KERNEL_MEMORY()->SystemHeapFree(qos.guest_address());
  return 0;
}

u32 NetDll_XNetQosListen_entry(u32 caller, mapped_void id, mapped_void data, u32 data_size, u32 r7,
                               u32 flags) {
  if (!REXCVAR_GET(xnet_online)) return X_ERROR_FUNCTION_FAILED;
  // accepted; with XNET_QOS_LISTEN_SET_DATA (4) its data is what a probe of this copy answers.
  if ((flags & 0x4) && data) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(static_cast<void*>(data));
    StartLobbyBeacon();
    std::lock_guard lock(Lobby().mutex);
    Lobby().qos_data.assign(bytes, bytes + std::min<uint32_t>(data_size, 1500));
  }
  if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET XNetQosListen(size {}, bps {}, flags {:#x}) -> 0", data_size, r7, flags);
  return 0;
}

u32 NetDll_inet_addr_entry(mapped_string addr_ptr) {
  if (!addr_ptr) {
    return -1;
  }

  uint32_t addr = inet_addr(addr_ptr);
  // https://docs.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-inet_addr#return-value
  // Based on console research it seems like x360 uses old version of inet_addr
  // In case of empty string it return 0 instead of -1
  if (addr == -1 && !addr_ptr.value().length()) {
    return 0;
  }

  return rex::byte_swap(addr);
}

u32 NetDll_socket_entry(u32 caller, u32 af, u32 type, u32 protocol) {
  XSocket* socket = new XSocket(REX_KERNEL_STATE());
  X_STATUS result =
      socket->Initialize(XSocket::AddressFamily((uint32_t)af), XSocket::Type((uint32_t)type),
                         XSocket::Protocol((uint32_t)protocol));

  if (XFAILED(result)) {
    socket->Release();

    uint32_t error = xboxkrnl::xeRtlNtStatusToDosError(result);
    XThread::SetLastError(error);
    return -1;
  }

  return socket->handle();
}

u32 NetDll_closesocket_entry(u32 caller, u32 socket_handle) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  AbortReceives(socket_handle);
  // TODO: Absolutely delete this object. It is no longer valid after calling
  // closesocket.
  socket->Close();
  socket->ReleaseHandle();
  return 0;
}

i32 NetDll_shutdown_entry(u32 caller, u32 socket_handle, i32 how) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  if (how == 0 || how == 2) AbortReceives(socket_handle);  // SD_RECEIVE, SD_BOTH
  auto ret = socket->Shutdown(how);
  if (ret == -1) {
#if REX_PLATFORM_WIN32
    uint32_t error_code = WSAGetLastError();
    XThread::SetLastError(error_code);
#else
    XThread::SetLastError(0x0);
#endif
  }
  return ret;
}

u32 NetDll_setsockopt_entry(u32 caller, u32 socket_handle, u32 level, u32 optname,
                            mapped_void optval_ptr, u32 optlen) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->SetOption(level, optname, optval_ptr, optlen);
  return XSUCCEEDED(status) ? 0 : -1;
}

u32 NetDll_ioctlsocket_entry(u32 caller, u32 socket_handle, u32 cmd, mapped_void arg_ptr) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->IOControl(cmd, arg_ptr);
  if (XFAILED(status)) {
    XThread::SetLastError(xboxkrnl::xeRtlNtStatusToDosError(status));
    return -1;
  }

  // TODO
  return 0;
}

u32 NetDll_bind_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR_IN> name, u32 namelen) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR_IN native_name(name);
  // "any address" becomes this copy's own (xnet_address), so two copies on one PC (127.0.0.1,
  // 127.0.0.2) can both have the title's fixed ports.
  if (REXCVAR_GET(xnet_online) && native_name.sin_addr == 0 && !REXCVAR_GET(xnet_address).empty()) {
    native_name.sin_addr = ntohl(NativeAddress().s_addr);
  }
  if (REXCVAR_GET(xnet_trace)) {
    REXKRNL_INFO("XNET bind {:08X}:{}", uint32_t(native_name.sin_addr), uint16_t(native_name.sin_port));
  }
  X_STATUS status = socket->Bind(&native_name, namelen);
  if (XFAILED(status)) {
    XThread::SetLastError(xboxkrnl::xeRtlNtStatusToDosError(status));
    return -1;
  }

  return 0;
}

u32 NetDll_connect_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR> name, u32 namelen) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR native_name(name);
  // A title's own services: the title-server list gives it 10.77.254.1; with xnet_title_services_port set,
  // its connections there go to that port on this PC (a stand-in the title-specific code runs: nothing leaves).
  if (native_name.address_family == 2 && std::memcmp(native_name.sa_data + 2, kTitleServer, 4) == 0) {
    const int32_t port = REXCVAR_GET(xnet_title_services_port);
    if (port > 0 && port < 65536) {
      native_name.sa_data[0] = char(port >> 8), native_name.sa_data[1] = char(port & 0xFF);
      native_name.sa_data[2] = 127, native_name.sa_data[3] = 0, native_name.sa_data[4] = 0, native_name.sa_data[5] = 1;
      if (REXCVAR_GET(xnet_trace)) REXKRNL_INFO("XNET connect to the title's services -> 127.0.0.1:{}", port);
    }
  }
  X_STATUS status = socket->Connect(&native_name, namelen);
  if (XFAILED(status)) {
#if REX_PLATFORM_WIN32
    // the socket's own error (a non-blocking connect is WSAEWOULDBLOCK while it goes on), as the title expects
    XThread::SetLastError(WSAGetLastError());
#else
    XThread::SetLastError(xboxkrnl::xeRtlNtStatusToDosError(status));
#endif
    return -1;
  }

  return 0;
}

u32 NetDll_listen_entry(u32 caller, u32 socket_handle, i32 backlog) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  X_STATUS status = socket->Listen(backlog);
  if (XFAILED(status)) {
    XThread::SetLastError(xboxkrnl::xeRtlNtStatusToDosError(status));
    return -1;
  }

  return 0;
}

u32 NetDll_accept_entry(u32 caller, u32 socket_handle, ppc_ptr_t<XSOCKADDR> addr_ptr,
                        mapped_u32 addrlen_ptr) {
  if (!addr_ptr) {
    // WSAEFAULT
    XThread::SetLastError(0x271E);
    return -1;
  }

  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR native_addr(addr_ptr);
  int native_len = *addrlen_ptr;
  auto new_socket = socket->Accept(&native_addr, &native_len);
  if (new_socket) {
    addr_ptr->address_family = native_addr.address_family;
    std::memcpy(addr_ptr->sa_data, native_addr.sa_data, *addrlen_ptr - 2);
    *addrlen_ptr = native_len;

    return new_socket->handle();
  } else {
    return -1;
  }
}

struct x_fd_set {
  rex::be<uint32_t> fd_count;
  rex::be<uint32_t> fd_array[64];
};

struct host_set {
  uint32_t count;
  object_ref<XSocket> sockets[64];

  void Load(const x_fd_set* guest_set) {
    assert_true(guest_set->fd_count < 64);
    this->count = guest_set->fd_count;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket_handle = static_cast<X_HANDLE>(guest_set->fd_array[i]);
      if (socket_handle == -1) {
        this->count = i;
        break;
      }
      // Convert from Xenia -> native
      auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
      assert_not_null(socket);
      this->sockets[i] = socket;
    }
  }

  void Store(x_fd_set* guest_set) {
    guest_set->fd_count = 0;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket = this->sockets[i];
      guest_set->fd_array[guest_set->fd_count++] = socket->handle();
    }
  }

  void Store(fd_set* native_set) {
    FD_ZERO(native_set);
    for (uint32_t i = 0; i < this->count; ++i) {
      FD_SET(this->sockets[i]->native_handle(), native_set);
    }
  }

  void UpdateFrom(fd_set* native_set) {
    uint32_t new_count = 0;
    for (uint32_t i = 0; i < this->count; ++i) {
      auto socket = this->sockets[i];
      if (FD_ISSET(socket->native_handle(), native_set)) {
        this->sockets[new_count++] = socket;
      }
    }
    this->count = new_count;
  }
};

i32 NetDll_select_entry(i32 caller, i32 nfds, ppc_ptr_t<x_fd_set> readfds,
                        ppc_ptr_t<x_fd_set> writefds, ppc_ptr_t<x_fd_set> exceptfds,
                        mapped_void timeout_ptr) {
  host_set host_readfds = {};
  fd_set native_readfds = {};
  if (readfds) {
    host_readfds.Load(readfds);
    host_readfds.Store(&native_readfds);
  }
  host_set host_writefds = {};
  fd_set native_writefds = {};
  if (writefds) {
    host_writefds.Load(writefds);
    host_writefds.Store(&native_writefds);
  }
  host_set host_exceptfds = {};
  fd_set native_exceptfds = {};
  if (exceptfds) {
    host_exceptfds.Load(exceptfds);
    host_exceptfds.Store(&native_exceptfds);
  }
  timeval* timeout_in = nullptr;
  timeval timeout;
  if (timeout_ptr) {
    timeout = {static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[0]),
               static_cast<int32_t>(timeout_ptr.as_array<int32_t>()[1])};
    chrono::Clock::ScaleGuestDurationTimeval(reinterpret_cast<int32_t*>(&timeout.tv_sec),
                                             reinterpret_cast<int32_t*>(&timeout.tv_usec));
    timeout_in = &timeout;
  }
  int ret = select(nfds, readfds ? &native_readfds : nullptr, writefds ? &native_writefds : nullptr,
                   exceptfds ? &native_exceptfds : nullptr, timeout_in);
  if (readfds) {
    host_readfds.UpdateFrom(&native_readfds);
    host_readfds.Store(readfds);
  }
  if (writefds) {
    host_writefds.UpdateFrom(&native_writefds);
    host_writefds.Store(writefds);
  }
  if (exceptfds) {
    host_exceptfds.UpdateFrom(&native_exceptfds);
    host_exceptfds.Store(exceptfds);
  }

  // TODO(gibbed): modify ret to be what's actually copied to the guest fd_sets?
  return ret;
}

u32 NetDll_recv_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len, u32 flags) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  const int got = socket->Recv(buf_ptr, buf_len, flags);
  if (REXCVAR_GET(xnet_trace)) {
    static std::atomic<int> traced{0};
    if (traced++ < 2000 && (got != 1 || buf_len != 1 || traced % 50 == 0))
      REXKRNL_INFO("XNET recv socket {:08X} len {} flags {} -> {} (error {})", socket_handle, buf_len, flags, got,
                   got < 0 ? XThread::GetLastError() : 0);
  }
  return got;
}

u32 NetDll_recvfrom_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len,
                          u32 flags, ppc_ptr_t<XSOCKADDR_IN> from_ptr, mapped_u32 fromlen_ptr) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR_IN native_from;
  if (from_ptr) {
    native_from = *from_ptr;
  }
  uint32_t native_fromlen = fromlen_ptr ? fromlen_ptr.value() : 0;
  int ret =
      socket->RecvFrom(buf_ptr, buf_len, flags, &native_from, fromlen_ptr ? &native_fromlen : 0);

  if (from_ptr) {
    from_ptr->sin_family = native_from.sin_family;
    from_ptr->sin_port = native_from.sin_port;
    from_ptr->sin_addr = native_from.sin_addr;
    std::memset(from_ptr->x_sin_zero, 0, sizeof(from_ptr->x_sin_zero));
  }
  if (fromlen_ptr) {
    *fromlen_ptr = native_fromlen;
  }

  if (ret == -1) {
// TODO: Better way of getting the error code
#if REX_PLATFORM_WIN32
    uint32_t error_code = WSAGetLastError();
    XThread::SetLastError(error_code);
#else
    XThread::SetLastError(0x0);
#endif
  }

  return ret;
}

u32 NetDll_send_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len, u32 flags) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  return socket->Send(buf_ptr, buf_len, flags);
}

u32 NetDll_sendto_entry(u32 caller, u32 socket_handle, mapped_void buf_ptr, u32 buf_len, u32 flags,
                        ppc_ptr_t<XSOCKADDR_IN> to_ptr, u32 to_len) {
  auto socket = REX_KERNEL_OBJECTS()->LookupObject<XSocket>(socket_handle);
  if (!socket) {
    // WSAENOTSOCK
    XThread::SetLastError(0x2736);
    return -1;
  }

  N_XSOCKADDR_IN native_to(to_ptr);
  static std::atomic<int> traced{0};
  if (REXCVAR_GET(xnet_trace) && traced++ < 40) {
    REXKRNL_INFO("XNET sendto {:08X}:{} {} bytes", uint32_t(native_to.sin_addr), uint16_t(native_to.sin_port), buf_len);
  }
  return socket->SendTo(buf_ptr, buf_len, flags, &native_to, to_len);
}

u32 NetDll___WSAFDIsSet_entry(u32 socket_handle, ppc_ptr_t<x_fd_set> fd_set) {
  const uint8_t max_fd_count = std::min((uint32_t)fd_set->fd_count, uint32_t(64));
  for (uint8_t i = 0; i < max_fd_count; i++) {
    if (fd_set->fd_array[i] == socket_handle) {
      return 1;
    }
  }
  return 0;
}

void NetDll_WSASetLastError_entry(u32 error_code) {
  XThread::SetLastError(error_code);
}

}  // namespace xam
}  // namespace kernel
}  // namespace rex

REX_EXPORT(__imp__NetDll_XNetStartup, rex::kernel::xam::NetDll_XNetStartup_entry)
REX_EXPORT(__imp__NetDll_XNetCleanup, rex::kernel::xam::NetDll_XNetCleanup_entry)
REX_EXPORT(__imp__NetDll_XNetGetOpt, rex::kernel::xam::NetDll_XNetGetOpt_entry)
REX_EXPORT(__imp__NetDll_XNetRandom, rex::kernel::xam::NetDll_XNetRandom_entry)
REX_EXPORT(__imp__NetDll_WSAStartup, rex::kernel::xam::NetDll_WSAStartup_entry)
REX_EXPORT(__imp__NetDll_WSACleanup, rex::kernel::xam::NetDll_WSACleanup_entry)
REX_EXPORT(__imp__NetDll_WSAGetLastError, rex::kernel::xam::NetDll_WSAGetLastError_entry)
REX_EXPORT(__imp__NetDll_WSARecvFrom, rex::kernel::xam::NetDll_WSARecvFrom_entry)
REX_EXPORT(__imp__NetDll_WSASendTo, rex::kernel::xam::NetDll_WSASendTo_entry)
REX_EXPORT(__imp__NetDll_WSAWaitForMultipleEvents,
           rex::kernel::xam::NetDll_WSAWaitForMultipleEvents_entry)
REX_EXPORT(__imp__NetDll_WSACreateEvent, rex::kernel::xam::NetDll_WSACreateEvent_entry)
REX_EXPORT(__imp__NetDll_WSACloseEvent, rex::kernel::xam::NetDll_WSACloseEvent_entry)
REX_EXPORT(__imp__NetDll_WSAResetEvent, rex::kernel::xam::NetDll_WSAResetEvent_entry)
REX_EXPORT(__imp__NetDll_WSASetEvent, rex::kernel::xam::NetDll_WSASetEvent_entry)
REX_EXPORT(__imp__NetDll_XNetGetTitleXnAddr, rex::kernel::xam::NetDll_XNetGetTitleXnAddr_entry)
REX_EXPORT(__imp__NetDll_XNetGetDebugXnAddr, rex::kernel::xam::NetDll_XNetGetDebugXnAddr_entry)
REX_EXPORT(__imp__NetDll_XNetXnAddrToMachineId,
           rex::kernel::xam::NetDll_XNetXnAddrToMachineId_entry)
REX_EXPORT(__imp__NetDll_XNetInAddrToString, rex::kernel::xam::NetDll_XNetInAddrToString_entry)
REX_EXPORT(__imp__NetDll_XNetXnAddrToInAddr, rex::kernel::xam::NetDll_XNetXnAddrToInAddr_entry)
REX_EXPORT(__imp__NetDll_XNetInAddrToXnAddr, rex::kernel::xam::NetDll_XNetInAddrToXnAddr_entry)
REX_EXPORT(__imp__NetDll_XNetSetSystemLinkPort,
           rex::kernel::xam::NetDll_XNetSetSystemLinkPort_entry)
REX_EXPORT(__imp__NetDll_XNetGetEthernetLinkStatus,
           rex::kernel::xam::NetDll_XNetGetEthernetLinkStatus_entry)
REX_EXPORT(__imp__NetDll_XNetDnsLookup, rex::kernel::xam::NetDll_XNetDnsLookup_entry)
REX_EXPORT(__imp__NetDll_XNetDnsRelease, rex::kernel::xam::NetDll_XNetDnsRelease_entry)
REX_EXPORT(__imp__NetDll_XNetQosServiceLookup, rex::kernel::xam::NetDll_XNetQosServiceLookup_entry)
REX_EXPORT(__imp__NetDll_XNetQosRelease, rex::kernel::xam::NetDll_XNetQosRelease_entry)
REX_EXPORT(__imp__NetDll_XNetQosListen, rex::kernel::xam::NetDll_XNetQosListen_entry)
REX_EXPORT(__imp__NetDll_inet_addr, rex::kernel::xam::NetDll_inet_addr_entry)
REX_EXPORT(__imp__NetDll_socket, rex::kernel::xam::NetDll_socket_entry)
REX_EXPORT(__imp__NetDll_closesocket, rex::kernel::xam::NetDll_closesocket_entry)
REX_EXPORT(__imp__NetDll_shutdown, rex::kernel::xam::NetDll_shutdown_entry)
REX_EXPORT(__imp__NetDll_setsockopt, rex::kernel::xam::NetDll_setsockopt_entry)
REX_EXPORT(__imp__NetDll_ioctlsocket, rex::kernel::xam::NetDll_ioctlsocket_entry)
REX_EXPORT(__imp__NetDll_bind, rex::kernel::xam::NetDll_bind_entry)
REX_EXPORT(__imp__NetDll_connect, rex::kernel::xam::NetDll_connect_entry)
REX_EXPORT(__imp__NetDll_listen, rex::kernel::xam::NetDll_listen_entry)
REX_EXPORT(__imp__NetDll_accept, rex::kernel::xam::NetDll_accept_entry)
REX_EXPORT(__imp__NetDll_select, rex::kernel::xam::NetDll_select_entry)
REX_EXPORT(__imp__NetDll_recv, rex::kernel::xam::NetDll_recv_entry)
REX_EXPORT(__imp__NetDll_recvfrom, rex::kernel::xam::NetDll_recvfrom_entry)
REX_EXPORT(__imp__NetDll_send, rex::kernel::xam::NetDll_send_entry)
REX_EXPORT(__imp__NetDll_sendto, rex::kernel::xam::NetDll_sendto_entry)
REX_EXPORT(__imp__NetDll___WSAFDIsSet, rex::kernel::xam::NetDll___WSAFDIsSet_entry)
REX_EXPORT(__imp__NetDll_WSASetLastError, rex::kernel::xam::NetDll_WSASetLastError_entry)

REX_EXPORT_STUB(__imp__NetDll_UpnpActionCalculateWorkBufferSize);
REX_EXPORT_STUB(__imp__NetDll_UpnpActionCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpActionGetResults);
REX_EXPORT_STUB(__imp__NetDll_UpnpCleanup);
REX_EXPORT_STUB(__imp__NetDll_UpnpCloseHandle);
REX_EXPORT_STUB(__imp__NetDll_UpnpDescribeCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpDescribeGetResults);
REX_EXPORT_STUB(__imp__NetDll_UpnpDoWork);
REX_EXPORT_STUB(__imp__NetDll_UpnpEventCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpEventGetCurrentState);
REX_EXPORT_STUB(__imp__NetDll_UpnpEventUnsubscribe);
REX_EXPORT_STUB(__imp__NetDll_UpnpSearchCreate);
REX_EXPORT_STUB(__imp__NetDll_UpnpSearchGetDevices);
REX_EXPORT_STUB(__imp__NetDll_UpnpStartup);
REX_EXPORT_STUB(__imp__NetDll_WSACancelOverlappedIO);
REX_EXPORT_STUB(__imp__NetDll_WSAEventSelect);
REX_EXPORT(__imp__NetDll_WSAGetOverlappedResult, rex::kernel::xam::NetDll_WSAGetOverlappedResult_entry)
REX_EXPORT_STUB(__imp__NetDll_WSARecv);
REX_EXPORT_STUB(__imp__NetDll_WSASend);
REX_EXPORT_STUB(__imp__NetDll_WSAStartupEx);
REX_EXPORT_STUB(__imp__NetDll_XHttpCloseHandle);
REX_EXPORT_STUB(__imp__NetDll_XHttpConnect);
REX_EXPORT_STUB(__imp__NetDll_XHttpCrackUrl);
REX_EXPORT_STUB(__imp__NetDll_XHttpCrackUrlW);
REX_EXPORT_STUB(__imp__NetDll_XHttpCreateUrl);
REX_EXPORT_STUB(__imp__NetDll_XHttpCreateUrlW);
REX_EXPORT_STUB(__imp__NetDll_XHttpDoWork);
REX_EXPORT_STUB(__imp__NetDll_XHttpGetPerfCounters);
REX_EXPORT_STUB(__imp__NetDll_XHttpOpen);
REX_EXPORT_STUB(__imp__NetDll_XHttpOpenRequest);
REX_EXPORT_STUB(__imp__NetDll_XHttpOpenRequestUsingMemory);
REX_EXPORT_STUB(__imp__NetDll_XHttpQueryAuthSchemes);
REX_EXPORT_STUB(__imp__NetDll_XHttpQueryHeaders);
REX_EXPORT_STUB(__imp__NetDll_XHttpQueryOption);
REX_EXPORT_STUB(__imp__NetDll_XHttpReadData);
REX_EXPORT_STUB(__imp__NetDll_XHttpReceiveResponse);
REX_EXPORT_STUB(__imp__NetDll_XHttpResetPerfCounters);
REX_EXPORT_STUB(__imp__NetDll_XHttpSendRequest);
REX_EXPORT_STUB(__imp__NetDll_XHttpSetCredentials);
REX_EXPORT_STUB(__imp__NetDll_XHttpSetOption);
REX_EXPORT_STUB(__imp__NetDll_XHttpSetStatusCallback);
REX_EXPORT_STUB(__imp__NetDll_XHttpShutdown);
REX_EXPORT_STUB(__imp__NetDll_XHttpStartup);
REX_EXPORT_STUB(__imp__NetDll_XHttpWriteData);
REX_EXPORT(__imp__NetDll_XNetConnect, rex::kernel::xam::NetDll_XNetConnect_entry)
REX_EXPORT(__imp__NetDll_XNetCreateKey, rex::kernel::xam::NetDll_XNetCreateKey_entry)
REX_EXPORT_STUB(__imp__NetDll_XNetDnsReverseLookup);
REX_EXPORT_STUB(__imp__NetDll_XNetDnsReverseRelease);
REX_EXPORT_STUB(__imp__NetDll_XNetGetBroadcastVersionStatus);
REX_EXPORT(__imp__NetDll_XNetGetConnectStatus, rex::kernel::xam::NetDll_XNetGetConnectStatus_entry)
REX_EXPORT_STUB(__imp__NetDll_XNetGetSystemLinkPort);
REX_EXPORT_STUB(__imp__NetDll_XNetGetXnAddrPlatform);
REX_EXPORT_STUB(__imp__NetDll_XNetInAddrToServer);
REX_EXPORT_STUB(__imp__NetDll_XNetQosGetListenStats);
REX_EXPORT(__imp__NetDll_XNetQosLookup, rex::kernel::xam::NetDll_XNetQosLookup_entry)
REX_EXPORT(__imp__NetDll_XNetRegisterKey, rex::kernel::xam::NetDll_XNetRegisterKey_entry)
REX_EXPORT_STUB(__imp__NetDll_XNetReplaceKey);
REX_EXPORT(__imp__NetDll_XNetServerToInAddr, rex::kernel::xam::NetDll_XNetServerToInAddr_entry)
REX_EXPORT(__imp__XNetLogonGetTitleID, rex::kernel::xam::XNetLogonGetTitleID_entry)
REX_EXPORT(__imp__XNetLogonGetMachineID, rex::kernel::xam::XNetLogonGetMachineID_entry)
REX_EXPORT_STUB(__imp__NetDll_XNetSetOpt);
REX_EXPORT_STUB(__imp__NetDll_XNetStartupEx);
REX_EXPORT_STUB(__imp__NetDll_XNetTsAddrToInAddr);
REX_EXPORT_STUB(__imp__NetDll_XNetUnregisterInAddr);
REX_EXPORT_STUB(__imp__NetDll_XNetUnregisterKey);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadContinue);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadGetParseTime);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadGetReceivedDataSize);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadStart);
REX_EXPORT_STUB(__imp__NetDll_XmlDownloadStop);
REX_EXPORT_STUB(__imp__NetDll_XnpCapture);
REX_EXPORT_STUB(__imp__NetDll_XnpConfig);
REX_EXPORT_STUB(__imp__NetDll_XnpConfigUPnP);
REX_EXPORT_STUB(__imp__NetDll_XnpConfigUPnPPortAndExternalAddr);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptRecv);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptSetCallbacks);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptSetExtendedReceiveCallback);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptXmit);
REX_EXPORT_STUB(__imp__NetDll_XnpEthernetInterceptXmitAsIp);
REX_EXPORT_STUB(__imp__NetDll_XnpGetActiveSocketList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetConfigStatus);
REX_EXPORT_STUB(__imp__NetDll_XnpGetKeyList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetQosLookupList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetSecAssocList);
REX_EXPORT_STUB(__imp__NetDll_XnpGetVlanXboxName);
REX_EXPORT_STUB(__imp__NetDll_XnpLoadConfigParams);
REX_EXPORT_STUB(__imp__NetDll_XnpLoadMachineAccount);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonClearChallenge);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonClearQEvent);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetChallenge);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetQFlags);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetQVals);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonGetStatus);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetChallengeResponse);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetPState);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetQEvent);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetQFlags);
REX_EXPORT_STUB(__imp__NetDll_XnpLogonSetQVals);
REX_EXPORT_STUB(__imp__NetDll_XnpNoteSystemTime);
REX_EXPORT_STUB(__imp__NetDll_XnpPersistTitleState);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistoryGetAggregateMeasurement);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistoryGetEntries);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistoryLoad);
REX_EXPORT_STUB(__imp__NetDll_XnpQosHistorySaveMeasurements);
REX_EXPORT_STUB(__imp__NetDll_XnpRegisterKeyForCallerType);
REX_EXPORT_STUB(__imp__NetDll_XnpReplaceKeyForCallerType);
REX_EXPORT_STUB(__imp__NetDll_XnpSaveConfigParams);
REX_EXPORT_STUB(__imp__NetDll_XnpSaveMachineAccount);
REX_EXPORT_STUB(__imp__NetDll_XnpSetVlanXboxName);
REX_EXPORT_STUB(__imp__NetDll_XnpToolIpProxyInject);
REX_EXPORT_STUB(__imp__NetDll_XnpToolSetCallbacks);
REX_EXPORT_STUB(__imp__NetDll_XnpUnregisterKeyForCallerType);
REX_EXPORT_STUB(__imp__NetDll_XnpUpdateConfigParams);
REX_EXPORT_STUB(__imp__NetDll_getpeername);
REX_EXPORT(__imp__NetDll_getsockname, rex::kernel::xam::NetDll_getsockname_entry)
REX_EXPORT(__imp__NetDll_getsockopt, rex::kernel::xam::NetDll_getsockopt_entry)
