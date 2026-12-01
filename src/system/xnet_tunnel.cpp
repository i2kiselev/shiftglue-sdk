/**
 * @file        system/xnet_tunnel.cpp
 * @brief       The race tunnel: network play without a VPN (see xnet_tunnel.h).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Network play without a VPN: see xnet_tunnel.h.
extern "C" {
#include <monocypher.h>
}
#include <rex/system/xnet_tunnel.h>

#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <process.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <sstream>
#include <atomic>
#include <array>
#include <bitset>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <thread>
#include <tuple>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/net/socket.h>

REXCVAR_DEFINE_BOOL(xnet_relay_host, false, "Kernel", "Network play: this game is the relay the other players join");
REXCVAR_DEFINE_STRING(xnet_relay_join, "", "Kernel",
                      "Network play: the relay to join, as port:key:address[,address] (IPv4 or IPv6)");
REXCVAR_DEFINE_INT32(xnet_relay_port, 47624, "Kernel", "Network play: the UDP port a hosting game's relay listens on");
REXCVAR_DEFINE_STRING(xnet_relay_key, "", "Kernel", "Network play: a hosting relay's key (hex); empty makes a new one");
REXCVAR_DEFINE_BOOL(xnet_stats, false, "Diagnostics", "Network play: log each flow's packet rate, size and timing every 5 s");
REXCVAR_DEFINE_STRING(xnet_dump_file, "", "Diagnostics",
                      "Network play test: record each packet's time, size and first 48 bytes to <this>.<process id>.txt");
REXCVAR_DEFINE_INT32(xnet_send_copies, 1, "Kernel",
                     "Network play: how many times each packet is sent (1-3). Extra copies hide lost packets from the game");
REXCVAR_DEFINE_INT32(xnet_sim_delay_ms, 0, "Diagnostics", "Network play test: added delay on every received packet (ms)");
REXCVAR_DEFINE_INT32(xnet_sim_jitter_ms, 0, "Diagnostics", "Network play test: random extra delay, up to this (ms)");
REXCVAR_DEFINE_INT32(xnet_sim_loss_permille, 0, "Diagnostics", "Network play test: received packets dropped, per thousand");
REXCVAR_DEFINE_BOOL(xnet_help_relay, true, "Kernel",
                    "Network play: carry the race for a player in it who can't reach the host (the friend relay)");
REXCVAR_DEFINE_BOOL(xnet_sim_no_direct, false, "Diagnostics",
                    "Network play test: a joining game never reaches the host directly (only through a helper)");
REXCVAR_DEFINE_BOOL(xnet_sim_restricted, false, "Diagnostics",
                    "Network play test: a hosting game acts as behind a strict router: a new player's join is ignored "
                    "until this game has punched toward someone in the last 10 s (hole punching)");

namespace rex::system::tunnel {
namespace {

#if REX_PLATFORM_WIN32
using Socket = SOCKET;
using AddrLen = int;
constexpr Socket kNoSocket = INVALID_SOCKET;
#else
using Socket = int;
using AddrLen = socklen_t;
constexpr Socket kNoSocket = -1;
#endif

enum Type : uint8_t { kJoin = 1, kWelcome = 2, kData = 3, kPing = 4, kPong = 5, kRelayOrder = 6, kRoster = 7 };

// All fields in network order.
struct Header {
  char magic[2];
  uint8_t type;
  uint8_t version;
  uint32_t key;
  uint32_t src;
  uint32_t dst;
  uint16_t sport;
  uint16_t dport;
};
static_assert(sizeof(Header) == 20);

constexpr uint8_t kVersion = 4;  // 3: sealed (below), a data packet's payload starts with its 32-bit packet number;
                                 // 4: title-neutral key labels, joins sign the race id

// Version 3 on the wire: an open part, then the sealed rest.
//   open:   'F' 'T', version, session (4), sender (8), counter (8, big-endian)          = kOpenSize bytes
//   sealed: type, src, dst, sport, dport (as Header, without magic/version/key), payload; then a 16-byte tag
// Sealed with XChaCha20-Poly1305 under the race key (from the race secret: the join code's / xnet_relay_key), the
// nonce = sender + counter: a packet that fails the tag, or is a replay of a counter already seen from that sender,
// is dropped before anything else reads it, so only players given the secret reach the game at all.
constexpr size_t kOpenSize = 2 + 1 + 4 + 8 + 8;
constexpr size_t kInnerHeader = 1 + 4 + 4 + 2 + 2;
constexpr size_t kTag = 16;
constexpr size_t kSealExtra = kOpenSize + kInnerHeader + kTag;
constexpr size_t kMaxPayload = 8192;
constexpr size_t kFrameExtra = 4;
constexpr size_t kSeenWindow = 1024;
// A join carries the player's identity (public key 32 + signature 64): larger than its answer, so the relay
// can't be used to amplify traffic.
constexpr size_t kJoinIdentity = 96;
constexpr size_t kJoinSize = kSealExtra + kJoinIdentity;
constexpr size_t kMaxQueued = 512;
constexpr size_t kMaxClients = 15;
constexpr uint32_t kMaxPacketsPerSecond = 3000;
constexpr auto kClientTimeout = std::chrono::seconds(20);
constexpr auto kPingEvery = std::chrono::seconds(2);
constexpr auto kRejoinAfter = std::chrono::seconds(5);
constexpr auto kRejoinEvery = std::chrono::seconds(1);
// Host migration: the host sends its players the race's roster this often; a player that hears nothing from
// the host for kTakeOverAfter goes to the successor (the lowest race address in the roster: the same for everyone),
// which takes over the hub; a successor that doesn't answer within kSuccessorWait is passed over for the next.
constexpr auto kRosterEvery = std::chrono::seconds(3);
constexpr auto kTakeOverAfter = std::chrono::seconds(4);  // short: the game drops a peer it hears nothing from for long
constexpr auto kSuccessorWait = std::chrono::seconds(5);
constexpr auto kFirstWait = std::chrono::seconds(6);
const uint32_t kHostAddress = htonl(0x0A4D0001);       // 10.77.0.1
const uint32_t kNetBroadcast = htonl(0x0A4DFFFF);      // 10.77.255.255

using Clock = std::chrono::steady_clock;

struct Client {
  sockaddr_in6 endpoint{};
  uint32_t address = 0;
  std::array<uint8_t, 32> key{};  // the public key its join was signed with (all zero: unsigned)
  std::string mapped;             // its race socket as the internet sees it, when it has told me (a helper)
  Clock::time_point last_heard{};
  Clock::time_point window{};
  uint32_t packets = 0;
};

struct Datagram {
  uint32_t from_ip;
  uint16_t from_port;
  std::vector<uint8_t> data;
  Clock::time_point due{};  // not handed to the title before this
};

// One direction of one port pair, over the current stats window.
struct Flow {
  uint32_t packets = 0;
  uint64_t bytes = 0;
  uint32_t largest = 0;
  Clock::time_point last{};
  std::vector<float> gaps_ms;
};
std::mutex g_stats_mutex;
std::map<std::tuple<char, uint16_t, uint16_t>, Flow> g_flows;
Clock::time_point g_stats_at{};

void CountPacket(char direction, uint16_t from_port, uint16_t to_port, size_t size) {
  if (!REXCVAR_GET(xnet_stats)) return;
  const auto now = Clock::now();
  std::lock_guard lock(g_stats_mutex);
  Flow& flow = g_flows[{direction, from_port, to_port}];
  if (flow.packets && flow.gaps_ms.size() < 4096) {
    flow.gaps_ms.push_back(std::chrono::duration<float, std::milli>(now - flow.last).count());
  }
  flow.last = now;
  flow.packets++;
  flow.bytes += size;
  flow.largest = std::max(flow.largest, uint32_t(size));
}

void DumpPacket(char direction, uint32_t peer, uint16_t from_port, uint16_t to_port, const void* data, size_t size) {
  const std::string path = REXCVAR_GET(xnet_dump_file);
  if (path.empty()) return;
  static std::mutex mutex;
  static FILE* file = nullptr;
  static const auto start = Clock::now();
  std::lock_guard lock(mutex);
  if (!file) {
#if REX_PLATFORM_WIN32
    const int id = _getpid();
#else
    const int id = getpid();
#endif
    file = std::fopen(fmt::format("{}.{}.txt", path, id).c_str(), "w");
    if (!file) return;
  }
  const auto ms = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count() / 1000.0;
  std::fprintf(file, "%.1f %c %08X %u %u %zu ", ms, direction, ntohl(peer), from_port, to_port, size);
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < std::min<size_t>(size, 48); ++i) std::fprintf(file, "%02X", bytes[i]);
  std::fputc('\n', file);
  std::fflush(file);
}

void StatsTick(Clock::time_point now) {
  if (!REXCVAR_GET(xnet_stats)) return;
  std::lock_guard lock(g_stats_mutex);
  if (g_stats_at == Clock::time_point{}) g_stats_at = now;
  const float seconds = std::chrono::duration<float>(now - g_stats_at).count();
  if (seconds < 5) return;
  for (auto& [key, flow] : g_flows) {
    if (flow.packets < 5) continue;
    std::sort(flow.gaps_ms.begin(), flow.gaps_ms.end());
    const auto at = [&](double p) { return flow.gaps_ms.empty() ? 0.f : flow.gaps_ms[size_t(p * (flow.gaps_ms.size() - 1))]; };
    REXKRNL_INFO("XNET stats {} {}->{}: {:.1f} pkt/s, {:.1f} kbit/s, avg {} max {} bytes, gap ms p50 {:.1f} p95 {:.1f} max {:.1f}",
                 std::get<0>(key) == '>' ? "out" : "in", std::get<1>(key), std::get<2>(key), flow.packets / seconds,
                 flow.bytes * 8 / seconds / 1000, flow.bytes / flow.packets, flow.largest, at(0.5), at(0.95), at(1.0));
  }
  g_flows.clear();
  g_stats_at = now;
}


std::atomic<bool> g_active{false};
std::atomic<uint32_t> g_address{0};
std::atomic<uint16_t> g_next_port{49152};
Socket g_socket = kNoSocket;
std::atomic<bool> g_hosting{false};  // read by the game's send path and the network thread
std::atomic<int64_t> g_punched_at{0};      // when this game last punched (ms, steady clock): xnet_sim_restricted
std::string g_key_text;                 // the race secret as given (hex): what a join code carries
std::array<uint8_t, 32> g_race_key{};   // from it: seals every packet
std::array<uint8_t, 32> g_race_id{};    // from it too: what joins sign
uint32_t g_session = 0;                 // from it, in the open: a packet of another race is dropped at once
std::array<uint8_t, 8> g_sender{};     // this game's sender id (random each start): with the counter, the nonce
std::atomic<uint64_t> g_counter{0};
std::mutex g_replay_mutex;
struct Replay {
  uint64_t newest = 0;
  std::bitset<1024> seen;
  uint64_t used = 0;  // when last heard from (a running count), to forget the quietest first
};
std::map<uint64_t, Replay> g_replay;  // per sender
constexpr size_t kMaxSenders = 256;    // a race has 16 players at most; a player making up sender ids can't grow it
uint64_t g_replay_clock = 0;
std::atomic<uint64_t> g_dropped_unsealed{0}, g_dropped_replays{0}, g_turned_away{0};
std::mutex g_join_mutex;
JoinSigner g_join_signer;
JoinAdmission g_join_admission;

// What a join's signature covers: 'rex-join' + the race's id (a hash of the whole race secret, not the key itself),
// so a signed join can't be replayed into any other race (the 32-bit session alone could match one).
std::vector<uint8_t> JoinMessage() {
  std::vector<uint8_t> m = {'r', 'e', 'x', '-', 'j', 'o', 'i', 'n'};
  m.insert(m.end(), g_race_id.begin(), g_race_id.end());
  return m;
}

// This player's identity for a join (zeros when there is none).
std::array<uint8_t, kJoinIdentity> JoinIdentity() {
  std::array<uint8_t, kJoinIdentity> out{};
  JoinSigner signer;
  {
    std::lock_guard lock(g_join_mutex);
    signer = g_join_signer;
  }
  const auto m = JoinMessage();
  if (signer && !signer(m.data(), m.size(), out.data(), out.data() + 32)) out.fill(0);
  return out;
}  // logged now and then (security checks)

// Per sender (address + port), checked BEFORE any decryption: a packet budget per second, and a sender whose
// packets keep failing the seal is ignored for a while. Loop thread only.
struct SenderBudget {
  Clock::time_point window{}, ignored_until{};
  uint32_t packets = 0, failures = 0;
};
std::map<std::string, SenderBudget> g_budgets;
constexpr uint32_t kSenderPacketsPerSecond = 2000;  // the game sends ~60-120 a second per player
constexpr uint32_t kSenderFailuresAllowed = 50;     // failed seals per second before the sender is ignored
constexpr auto kIgnoreFor = std::chrono::seconds(30);
std::atomic<uint64_t> g_dropped_budget{0};
std::atomic<Clock::time_point> g_flooded_until{Clock::time_point{}};
constexpr uint64_t kFloodDrops = 2000;  // dropped in one 5 s window: a flood

std::string SenderKey(const sockaddr_in6& from) {
  return std::string(reinterpret_cast<const char*>(&from.sin6_addr), 16) +
         std::string(reinterpret_cast<const char*>(&from.sin6_port), 2);
}

// True when this packet may be opened at all.
bool WithinBudget(const sockaddr_in6& from, Clock::time_point now) {
  if (g_budgets.size() > 8192) g_budgets.clear();  // a spray from many addresses: start again rather than grow
  SenderBudget& b = g_budgets[SenderKey(from)];
  if (now < b.ignored_until) {
    g_dropped_budget.fetch_add(1);
    return false;
  }
  if (now - b.window >= std::chrono::seconds(1)) {
    b.window = now;
    b.packets = b.failures = 0;
  }
  if (++b.packets > kSenderPacketsPerSecond) {
    g_dropped_budget.fetch_add(1);
    return false;
  }
  return true;
}

void SealFailed(const sockaddr_in6& from, Clock::time_point now) {
  SenderBudget& b = g_budgets[SenderKey(from)];
  if (++b.failures > kSenderFailuresAllowed) {
    b.ignored_until = now + kIgnoreFor;
    REXKRNL_WARN("XNET relay: a sender sending packets not sealed for this race is ignored for 30 s");
  }
}

void SetRaceSecret(const std::string& secret) {
  g_key_text = secret;
  const std::string a = "rex-race-key:" + secret, b = "rex-race-session:" + secret;
  crypto_blake2b(g_race_key.data(), 32, reinterpret_cast<const uint8_t*>(a.data()), a.size());
  uint8_t h[32];
  crypto_blake2b(h, 32, reinterpret_cast<const uint8_t*>(b.data()), b.size());
  std::memcpy(&g_session, h, 4);
  const std::string c = "rex-race-id:" + secret;
  crypto_blake2b(g_race_id.data(), 32, reinterpret_cast<const uint8_t*>(c.data()), c.size());
  std::random_device random;
  for (auto& x : g_sender) x = uint8_t(random());
  g_counter = 1;
}

// A sender's counter seen before (or far too old): a replay. Under g_replay_mutex.
bool ReplayLocked(uint64_t sender, uint64_t counter) {
  if (g_replay.size() >= kMaxSenders && !g_replay.count(sender)) {
    auto quietest = g_replay.begin();
    for (auto it = g_replay.begin(); it != g_replay.end(); ++it)
      if (it->second.used < quietest->second.used) quietest = it;
    g_replay.erase(quietest);
  }
  Replay& r = g_replay[sender];
  r.used = ++g_replay_clock;
  if (counter > r.newest) {
    const uint64_t ahead = counter - r.newest;
    if (ahead >= r.seen.size()) {
      r.seen.reset();
    } else {
      for (uint64_t n = r.newest + 1; n < counter; ++n) r.seen.reset(n % r.seen.size());
    }
    r.newest = counter;
    r.seen.set(counter % r.seen.size());
    return false;
  }
  if (r.newest - counter >= r.seen.size() || r.seen.test(counter % r.seen.size())) return true;
  r.seen.set(counter % r.seen.size());
  return false;
}

// Opens a version 4 packet into header + payload (in `out`); false for anything not sealed for this race.
bool OpenPacket(const uint8_t* packet, size_t size, Header* header, std::vector<uint8_t>& out) {
  if (size < kSealExtra || packet[0] != 'F' || packet[1] != 'T' || packet[2] != kVersion) {
    g_dropped_unsealed.fetch_add(1);
    return false;
  }
  uint32_t session;
  std::memcpy(&session, packet + 3, 4);
  if (session != g_session) {
    g_dropped_unsealed.fetch_add(1);
    return false;
  }
  uint8_t nonce[24] = {};
  std::memcpy(nonce, packet + 7, 16);  // sender + counter
  const size_t sealed = size - kOpenSize - kTag;
  out.resize(sealed);
  if (crypto_aead_unlock(out.data(), packet + size - kTag, g_race_key.data(), nonce, packet, kOpenSize,
                         packet + kOpenSize, sealed) != 0) {
    g_dropped_unsealed.fetch_add(1);
    return false;
  }
  uint64_t sender = 0, counter = 0;
  for (int i = 0; i < 8; ++i) sender = (sender << 8) | packet[7 + i], counter = (counter << 8) | packet[15 + i];
  {
    std::lock_guard lock(g_replay_mutex);
    if (ReplayLocked(sender, counter)) {
      g_dropped_replays.fetch_add(1);
      return false;
    }
  }
  header->magic[0] = 'F', header->magic[1] = 'T';
  header->version = kVersion;
  header->key = 0;
  header->type = out[0];
  std::memcpy(&header->src, out.data() + 1, 4);
  std::memcpy(&header->dst, out.data() + 5, 4);
  std::memcpy(&header->sport, out.data() + 9, 2);
  std::memcpy(&header->dport, out.data() + 11, 2);
  out.erase(out.begin(), out.begin() + kInnerHeader);
  return true;
}
sockaddr_in6 g_host{};  // the host (or relay) I joined through: changed under g_relay_mutex
std::mutex g_mutex;  // the queues and the clients
std::map<uint16_t, std::deque<Datagram>> g_queues;
std::vector<Client> g_clients;

std::mutex g_control;         // starting and stopping
std::shared_mutex g_life;     // held shared while the title sends, so the socket can't close under it
// Never destroyed: the program can exit while connected (a joinable std::thread destroyed at exit ends in terminate).
std::thread& g_worker = *new std::thread;
bool g_applied = false;
std::atomic<bool> g_stop{false};
std::atomic<Link> g_link{Link::kOff};
std::atomic<uint32_t> g_generation{0};
std::atomic<int> g_sessions{0};
std::atomic<Clock::time_point> g_wait_until{Clock::time_point{}};

bool SameEndpoint(const sockaddr_in6& a, const sockaddr_in6& b) {
  return a.sin6_port == b.sin6_port && std::memcmp(&a.sin6_addr, &b.sin6_addr, sizeof(a.sin6_addr)) == 0;
}

// An address as this dual-stack socket wants it (IPv4 as ::ffff:a.b.c.d).
bool ToEndpoint(const std::string& text, uint16_t port, sockaddr_in6* out) {
  *out = {};
  out->sin6_family = AF_INET6;
  out->sin6_port = htons(port);
  if (inet_pton(AF_INET6, text.c_str(), &out->sin6_addr) == 1) return true;
  return inet_pton(AF_INET6, ("::ffff:" + text).c_str(), &out->sin6_addr) == 1;
}

// ---- the friend relay ----
// On the wire between helper and host: 'F' 'W', tag (4), then a whole sealed packet of the stuck player's.
// The host sees the stuck player at a made-up endpoint (fd46:4d34::tag, port 0): sends to it go wrapped to the helper.
struct RelayState {
  std::mutex mutex;
  std::map<uint32_t, sockaddr_in6> via;        // host: tag -> the helper carrying that player
  std::map<uint32_t, sockaddr_in6> carry_to;   // helper: tag -> the stuck player's endpoint
  std::map<std::string, uint32_t> carry_tag;   // helper: the stuck player's endpoint -> tag
  Clock::time_point help_until{};              // helper: carrying allowed until (the host's order, renewed)
  std::vector<sockaddr_in6> extra_hosts;       // joiner: other ways to the host (helpers)
};
// Never destroyed: a join still waiting for its host (a detached thread) uses it while the program exits.
RelayState& g_relay = *new RelayState;
std::mutex& g_relay_mutex = g_relay.mutex;
auto& g_via = g_relay.via;
auto& g_carry_to = g_relay.carry_to;
auto& g_carry_tag = g_relay.carry_tag;
auto& g_help_until = g_relay.help_until;
auto& g_extra_hosts = g_relay.extra_hosts;

// the race's players as the host last told me (under g_relay_mutex): who takes over if the host goes.
struct RosterEntry {
  uint32_t address = 0;
  std::array<uint8_t, 32> key{};
  std::vector<sockaddr_in6> endpoints;  // as the host saw it, then as the internet does
};
std::vector<RosterEntry>& g_roster = *new std::vector<RosterEntry>;
std::vector<sockaddr_in6>& g_successor = *new std::vector<sockaddr_in6>;  // joiner, while migrating
constexpr size_t kWrap = 6;
constexpr size_t kMaxCarried = 8;  // players one game carries (helper), or is reached through (host)

std::string EndpointKey(const sockaddr_in6& a) {
  return std::string(reinterpret_cast<const char*>(&a.sin6_addr), 16) + std::to_string(a.sin6_port);
}

sockaddr_in6 VirtualEndpoint(uint32_t tag) {
  sockaddr_in6 v{};
  v.sin6_family = AF_INET6;
  v.sin6_addr.s6_addr[0] = 0xFD, v.sin6_addr.s6_addr[1] = 0x46, v.sin6_addr.s6_addr[2] = 0x4D,
  v.sin6_addr.s6_addr[3] = 0x34;
  std::memcpy(&v.sin6_addr.s6_addr[12], &tag, 4);
  return v;
}

bool IsVirtual(const sockaddr_in6& a, uint32_t* tag) {
  if (a.sin6_port != 0 || a.sin6_addr.s6_addr[0] != 0xFD || a.sin6_addr.s6_addr[1] != 0x46 ||
      a.sin6_addr.s6_addr[2] != 0x4D || a.sin6_addr.s6_addr[3] != 0x34) {
    return false;
  }
  std::memcpy(tag, &a.sin6_addr.s6_addr[12], 4);
  return true;
}

std::vector<uint8_t> Wrap(uint32_t tag, const uint8_t* data, size_t size) {
  std::vector<uint8_t> w(kWrap + size);
  w[0] = 'F', w[1] = 'W';
  std::memcpy(w.data() + 2, &tag, 4);
  std::memcpy(w.data() + kWrap, data, size);
  return w;
}

// Every packet leaves through here: one for a carried player goes wrapped to their helper.
void SendBytes(const sockaddr_in6& to, const uint8_t* data, size_t size) {
  uint32_t tag = 0;
  if (IsVirtual(to, &tag)) {
    sockaddr_in6 via{};
    {
      std::lock_guard lock(g_relay_mutex);
      auto it = g_via.find(tag);
      if (it == g_via.end()) return;
      via = it->second;
    }
    const auto w = Wrap(tag, data, size);
    sendto(g_socket, reinterpret_cast<const char*>(w.data()), int(w.size()), 0, reinterpret_cast<const sockaddr*>(&via),
           sizeof(via));
    return;
  }
  sendto(g_socket, reinterpret_cast<const char*>(data), int(size), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

std::string EndpointText(const sockaddr_in6& a) {
  char text[INET6_ADDRSTRLEN] = {};
  if (IN6_IS_ADDR_V4MAPPED(&a.sin6_addr)) {
    inet_ntop(AF_INET, &a.sin6_addr.s6_addr[12], text, sizeof(text));
  } else {
    inet_ntop(AF_INET6, &a.sin6_addr, text, sizeof(text));
  }
  return std::string(text) + ":" + std::to_string(ntohs(a.sin6_port));
}

void SendRaw(const sockaddr_in6& to, Type type, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport,
             const void* data, size_t size) {
  thread_local std::vector<uint8_t> inner, packet;
  inner.resize(kInnerHeader + size);
  inner[0] = type;
  const uint16_t nsport = htons(sport), ndport = htons(dport);
  std::memcpy(inner.data() + 1, &src, 4);
  std::memcpy(inner.data() + 5, &dst, 4);
  std::memcpy(inner.data() + 9, &nsport, 2);
  std::memcpy(inner.data() + 11, &ndport, 2);
  if (size) std::memcpy(inner.data() + kInnerHeader, data, size);
  packet.resize(kOpenSize + inner.size() + kTag);
  packet[0] = 'F', packet[1] = 'T', packet[2] = kVersion;
  std::memcpy(packet.data() + 3, &g_session, 4);
  std::memcpy(packet.data() + 7, g_sender.data(), 8);
  const uint64_t counter = g_counter.fetch_add(1);
  for (int i = 0; i < 8; ++i) packet[15 + i] = uint8_t(counter >> (56 - 8 * i));
  uint8_t nonce[24] = {};
  std::memcpy(nonce, packet.data() + 7, 16);
  crypto_aead_lock(packet.data() + kOpenSize, packet.data() + kOpenSize + inner.size(), g_race_key.data(), nonce,
                   packet.data(), kOpenSize, inner.data(), inner.size());
  SendBytes(to, packet.data(), packet.size());
}

// Under g_mutex.
void DeliverLocked(uint16_t port, uint32_t from_ip, uint16_t from_port, const uint8_t* data, size_t size) {
  CountPacket('<', from_port, port, size);
  DumpPacket('<', from_ip, from_port, port, data, size);
  auto due = Clock::now();
  const int delay = REXCVAR_GET(xnet_sim_delay_ms), jitter = REXCVAR_GET(xnet_sim_jitter_ms);
  if (delay > 0 || jitter > 0) {
    thread_local std::mt19937 random{std::random_device{}()};
    due += std::chrono::milliseconds(delay + (jitter > 0 ? int(random() % uint32_t(jitter + 1)) : 0));
  }
  auto& queue = g_queues[port];
  if (queue.size() >= kMaxQueued) queue.pop_front();
  if (!queue.empty()) due = std::max(due, queue.back().due);  // a port's packets stay in order
  queue.push_back({from_ip, from_port, std::vector<uint8_t>(data, data + size), due});
}

// Which of a sender's packet numbers have arrived, so the extra copies of a packet reach the title once.
struct SeenPackets {
  bool started = false;
  uint32_t newest = 0;
  std::bitset<kSeenWindow> seen;
};
std::map<uint32_t, SeenPackets> g_seen;

// Under g_mutex.
bool AlreadySeenLocked(uint32_t sender, uint32_t number) {
  SeenPackets& s = g_seen[sender];
  const auto restart = [&] {
    s.started = true;
    s.newest = number;
    s.seen.reset();
    s.seen.set(number % kSeenWindow);
  };
  if (!s.started) {
    restart();
    return false;
  }
  const int32_t ahead = int32_t(number - s.newest);
  if (ahead > 0) {
    if (uint32_t(ahead) >= kSeenWindow) {
      restart();
      return false;
    }
    for (uint32_t n = s.newest + 1; n != number; ++n) s.seen.reset(n % kSeenWindow);
    s.seen.reset(number % kSeenWindow);
    s.newest = number;
    s.seen.set(number % kSeenWindow);
    return false;
  }
  if (ahead <= -int32_t(kSeenWindow)) {  // far behind: the sender has started again
    restart();
    return false;
  }
  if (s.seen.test(number % kSeenWindow)) return true;
  s.seen.set(number % kSeenWindow);
  return false;
}

// A data packet's payload as sent: its number, then what the title sent. Under g_mutex.
void DeliverFramedLocked(uint16_t port, uint32_t from_ip, uint16_t from_port, const uint8_t* data, size_t size) {
  if (size < kFrameExtra) return;
  if (const int loss = REXCVAR_GET(xnet_sim_loss_permille); loss > 0) {
    thread_local std::mt19937 random{std::random_device{}()};
    if (int(random() % 1000) < loss) return;
  }
  uint32_t number;
  std::memcpy(&number, data, sizeof(number));
  if (AlreadySeenLocked(from_ip, ntohl(number))) return;
  DeliverLocked(port, from_ip, from_port, data + kFrameExtra, size - kFrameExtra);
}

// The host passes a datagram on. Under g_mutex. `from`: the client it came from (nullptr: the host's own game).
void RouteLocked(const Client* from, uint32_t src, uint32_t dst, uint16_t sport, uint16_t dport, const uint8_t* data,
                 size_t size) {
  const bool broadcast = dst == INADDR_BROADCAST || dst == kNetBroadcast;
  if ((broadcast && from) || dst == g_address) DeliverFramedLocked(dport, src, sport, data, size);
  for (const Client& client : g_clients) {
    if (&client == from) continue;
    if (broadcast || client.address == dst) SendRaw(client.endpoint, kData, src, dst, sport, dport, data, size);
  }
}

uint32_t FreeAddressLocked() {
  for (uint32_t last = 2; last < 2 + kMaxClients; ++last) {
    const uint32_t address = htonl(0x0A4D0000 | last);
    if (address == g_address) continue;  // a hub that took over keeps its own number
    if (std::none_of(g_clients.begin(), g_clients.end(), [&](const Client& c) { return c.address == address; })) {
      return address;
    }
  }
  return 0;
}

void HostPacket(const Header& header, const uint8_t* payload, size_t size, const sockaddr_in6& from, size_t whole) {
  std::lock_guard lock(g_mutex);
  auto client = std::find_if(g_clients.begin(), g_clients.end(),
                             [&](const Client& c) { return SameEndpoint(c.endpoint, from); });
  const auto now = Clock::now();
  if (client == g_clients.end() && header.src && (header.type != kJoin || whole >= kJoinSize)) {
    // A phone network can change a player's port at any moment: same player and address, new port.
    client = std::find_if(g_clients.begin(), g_clients.end(), [&](const Client& c) {
      return c.address == header.src && std::memcmp(&c.endpoint.sin6_addr, &from.sin6_addr, sizeof(from.sin6_addr)) == 0;
    });
    if (client != g_clients.end()) client->endpoint = from;
  }
  if (header.type == kJoin) {
    if (whole < kJoinSize || size < kJoinIdentity) return;
    if (client == g_clients.end() && REXCVAR_GET(xnet_sim_restricted)) {
      const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
      if (ms - g_punched_at.load() > 10000) {
        static std::atomic<int> logged{0};
        if (logged++ < 3) REXKRNL_INFO("XNET relay: (test) a join was stopped by the strict router: no punch yet");
        return;
      }
    }
    if (client == g_clients.end()) {
      // who may join: the title decides from the join's signed identity
      JoinAdmission admission;
      {
        std::lock_guard lock(g_join_mutex);
        admission = g_join_admission;
      }
      const auto m = JoinMessage();
      if (admission && !admission(payload, m.data(), m.size(), payload + 32)) {
        if (g_turned_away.fetch_add(1) % 50 == 0) REXKRNL_WARN("XNET relay: a player who is not a friend was turned away");
        return;
      }
      // The same player (signed key) by another way: a joiner sends to all of the host's addresses (IPv6 and IPv4)
      // at once, and the first welcome it gets is its way in. Heard from in the last 2 s: this one is ignored (one
      // player, one place in the race); silent for longer (a new network, a rejoin): the new way replaces the old.
      static const std::array<uint8_t, 32> kUnsigned{};
      if (std::memcmp(payload, kUnsigned.data(), 32) != 0) {
        auto same = std::find_if(g_clients.begin(), g_clients.end(),
                                 [&](const Client& c) { return std::memcmp(c.key.data(), payload, 32) == 0; });
        if (same != g_clients.end()) {
          if (now - same->last_heard < std::chrono::seconds(2)) return;
          same->endpoint = from;
          client = same;
          REXKRNL_INFO("XNET relay: a player came back by another way");
        }
      }
    }
    if (client == g_clients.end()) {
      // Back after a long gap: the same number, if nobody has taken it.
      const uint32_t last = ntohl(header.src) & 0xFF;
      const bool wanted = (ntohl(header.src) & 0xFFFFFF00) == 0x0A4D0000 && last >= 2 && last < 2 + kMaxClients &&
                          header.src != g_address &&
                          std::none_of(g_clients.begin(), g_clients.end(),
                                       [&](const Client& c) { return c.address == header.src; });
      const uint32_t address = wanted ? header.src : FreeAddressLocked();
      if (!address) {
        REXKRNL_WARN("XNET relay: full, a player was turned away");
        return;
      }
      Client added;
      added.endpoint = from;
      added.address = address;
      std::memcpy(added.key.data(), payload, 32);
      added.window = now;
      g_clients.push_back(added);
      client = g_clients.end() - 1;
      in_addr shown{};
      shown.s_addr = address;
      REXKRNL_INFO("XNET relay: a player joined as {}", inet_ntoa(shown));
    }
    client->last_heard = now;
    // a player whose first join went unsigned (its identity wasn't ready) signs a later one: the roster needs its key
    static const std::array<uint8_t, 32> kNoKey{};
    if (client->key == kNoKey && std::memcmp(payload, kNoKey.data(), 32) != 0) {
      JoinAdmission check;
      {
        std::lock_guard lock(g_join_mutex);
        check = g_join_admission;
      }
      const auto m = JoinMessage();
      if (!check || check(payload, m.data(), m.size(), payload + 32)) std::memcpy(client->key.data(), payload, 32);
    }
    SendRaw(from, kWelcome, g_address, client->address, 0, 0, nullptr, 0);
    return;
  }
  if (client == g_clients.end()) return;
  client->last_heard = now;
  if (header.type == kRelayOrder) {
    // a helper's answer to my order: where the internet reaches its race socket (for a join code that points at it)
    if (size < 64) client->mapped.assign(reinterpret_cast<const char*>(payload), size);
    return;
  }
  if (header.type == kPing) {
    SendRaw(from, kPong, g_address, client->address, 0, 0, nullptr, 0);
  } else if (header.type == kData && header.src == client->address) {
    if (now - client->window >= std::chrono::seconds(1)) {
      client->window = now;
      client->packets = 0;
    }
    if (++client->packets > kMaxPacketsPerSecond) return;
    RouteLocked(&*client, header.src, header.dst, ntohs(header.sport), ntohs(header.dport), payload, size);
  }
}

// ---- hole punching: STUN on the race socket, and punch packets ----
std::mutex g_mapped_mutex;
std::string g_mapped;                      // the race socket's address as a STUN server saw it
std::array<uint8_t, 12> g_stun_id{};       // the transaction id of the last request
constexpr uint8_t kPunch[4] = {'F', 'P', 'C', 'H'};

// A STUN answer (to our last request) or a punch packet: handled here, never seen as a race packet.
// meeting point messages ("MP1 ..."), for the title (under g_side_mutex).
std::mutex g_side_mutex;
SideHandler& g_side_handler = *new SideHandler;

bool SideChannel(const uint8_t* p, int size, const sockaddr_in6& from) {
  if (size == 4 && std::equal(p, p + 4, kPunch)) return true;
  if (size > 4 && size <= 1500 && p[0] == 'M' && p[1] == 'P' && p[2] == '1' && p[3] == ' ') {
    SideHandler handler;
    {
      std::lock_guard lock(g_side_mutex);
      handler = g_side_handler;
    }
    if (handler) handler(EndpointText(from), std::string(reinterpret_cast<const char*>(p), size_t(size)));
    return true;
  }
  if (size < 20 || p[0] != 0x01 || p[1] != 0x01 || p[4] != 0x21 || p[5] != 0x12 || p[6] != 0xA4 || p[7] != 0x42) {
    return false;
  }
  {
    std::lock_guard lock(g_mapped_mutex);
    if (!std::equal(p + 8, p + 20, g_stun_id.begin())) return true;  // not ours: dropped all the same
  }
  for (int at = 20; at + 4 <= size;) {  // XOR-MAPPED-ADDRESS (0x0020), else MAPPED-ADDRESS (0x0001), IPv4
    const int type = p[at] << 8 | p[at + 1], len = p[at + 2] << 8 | p[at + 3];
    if (at + 4 + len > size) break;
    const uint8_t* v = p + at + 4;
    if ((type == 0x0020 || type == 0x0001) && len >= 8 && v[1] == 0x01) {
      uint16_t port = uint16_t(v[2] << 8 | v[3]);
      uint8_t ip[4] = {v[4], v[5], v[6], v[7]};
      if (type == 0x0020) {
        port ^= 0x2112;
        ip[0] ^= 0x21, ip[1] ^= 0x12, ip[2] ^= 0xA4, ip[3] ^= 0x42;
      }
      std::lock_guard lock(g_mapped_mutex);
      g_mapped = std::to_string(ip[0]) + "." + std::to_string(ip[1]) + "." + std::to_string(ip[2]) + "." +
                 std::to_string(ip[3]) + ":" + std::to_string(port);
      return true;
    }
    at += 4 + ((len + 3) & ~3);
  }
  return true;
}

void Loop() {
  std::vector<uint8_t> buffer(kSealExtra + kFrameExtra + kMaxPayload), opened;
  auto last_ping = Clock::now();
  auto last_heard = Clock::now();
  auto last_join = Clock::now();
  auto last_roster = Clock::now();
  uint32_t pings = 0;
  bool warned = false;
  // a joiner that lost its host: the roster sorted by race address, the one tried now and since when
  std::vector<RosterEntry> successors;
  size_t successor = 0;
  auto successor_since = Clock::now(), last_successor_join = Clock::now();
  while (!g_stop) {
    sockaddr_in6 from{};
    AddrLen from_len = sizeof(from);
    const int got = recvfrom(g_socket, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
    const auto now = Clock::now();
    StatsTick(now);
    // what was turned away, now and then: anything not sealed for this race never reaches the game
    static Clock::time_point dropped_logged{};
    static uint64_t shown_unsealed = 0, shown_replays = 0;
    static uint64_t window_total = 0;
    static Clock::time_point window_at{};
    if (now - window_at >= std::chrono::seconds(5)) {
      const uint64_t total = g_dropped_unsealed + g_dropped_replays + g_dropped_budget;
      if (total - window_total >= kFloodDrops) {
        if (now >= g_flooded_until.load()) {
          REXKRNL_WARN("XNET relay: this port is being flooded ({} junk packets in 5 s): dropped unopened",
                       total - window_total);
        }
        g_flooded_until = now + std::chrono::seconds(30);
      }
      window_total = total;
      window_at = now;
    }
    if (now - dropped_logged >= std::chrono::seconds(5) &&
        (g_dropped_unsealed != shown_unsealed || g_dropped_replays != shown_replays)) {
      dropped_logged = now;
      shown_unsealed = g_dropped_unsealed;
      shown_replays = g_dropped_replays;
      REXKRNL_INFO("XNET relay: dropped {} packets not sealed for this race and {} replays so far ({} over a sender's "
                   "budget)", shown_unsealed, shown_replays, g_dropped_budget.load());
    }
    if (g_hosting) {
      std::lock_guard lock(g_mutex);
      g_clients.erase(std::remove_if(g_clients.begin(), g_clients.end(),
                                     [&](const Client& c) {
                                       if (now - c.last_heard < kClientTimeout) return false;
                                       REXKRNL_INFO("XNET relay: a player timed out");
                                       return true;
                                     }),
                      g_clients.end());
      // the roster to every player (sealed, like all race packets): who takes over if this game goes
      if (now - last_roster >= kRosterEvery) {
        last_roster = now;
        std::string text;
        uint32_t tag = 0;
        for (const Client& c : g_clients) {
          if (IsVirtual(c.endpoint, &tag)) continue;  // carried by a helper: no way to it without me
          text += fmt::format("{:08X} ", ntohl(c.address));
          for (uint8_t b : c.key) text += fmt::format("{:02x}", b);
          text += " " + EndpointText(c.endpoint);
          if (!c.mapped.empty()) text += " " + c.mapped;
          text += "\n";
        }
        for (const Client& c : g_clients)
          if (!IsVirtual(c.endpoint, &tag)) SendRaw(c.endpoint, kRoster, g_address, c.address, 0, 0, text.data(), text.size());
      }
    } else {
      if (now - last_ping >= kPingEvery) {
        last_ping = now;
        SendRaw(g_host, kPing, g_address, kHostAddress, 0, 0, nullptr, 0);
        // my signed identity now and then (my first join may have gone before it was ready): the roster holds it
        if (++pings % 5 == 0) {
          const auto identity = JoinIdentity();
          SendRaw(g_host, kJoin, g_address, kHostAddress, 0, 0, identity.data(), identity.size());
        }
      }
      if (now - last_heard > kRejoinAfter) {
        // The host has gone or restarted: go on asking, so the player is back as soon as it is.
        g_link = Link::kConnecting;
        if (now - last_join >= kRejoinEvery) {
          last_join = now;
          // Says who this player was, so it comes back with the same address.
          const auto identity = JoinIdentity();
          SendRaw(g_host, kJoin, g_address, kHostAddress, 0, 0, identity.data(), identity.size());
        }
      }
      if (!warned && now - last_heard > kClientTimeout) {
        warned = true;
        REXKRNL_WARN("XNET relay: nothing from the host for a while");
      }
      // the host has gone: the successor takes over the hub, everyone else rejoins it with their old number
      if (now - last_heard > kTakeOverAfter) {
        if (successors.empty()) {
          std::lock_guard lock(g_relay_mutex);
          successors = g_roster;
          std::sort(successors.begin(), successors.end(),
                    [](const RosterEntry& a, const RosterEntry& b) { return ntohl(a.address) < ntohl(b.address); });
          successor = 0;
          successor_since = now;
          if (!successors.empty()) REXKRNL_WARN("XNET relay: the host is gone: moving the race to another player");
        }
        while (successor < successors.size() && successors[successor].address != g_address &&
               now - successor_since > kSuccessorWait) {
          ++successor;  // no answer: the next one
          successor_since = now;
        }
        if (successor < successors.size()) {
          const RosterEntry& next = successors[successor];
          if (next.address == g_address) {
            // this game takes over: the hub on its own socket, race key and number; the others come to it
            {
              std::lock_guard lock(g_mutex);
              g_clients.clear();
            }
            g_hosting = true;
            g_link = Link::kConnected;
            g_generation.fetch_add(1);
            for (const RosterEntry& e : successors)
              if (e.address != g_address)
                for (const auto& at : e.endpoints) Punch(EndpointText(at));  // open my router for them
            in_addr shown{};
            shown.s_addr = g_address;
            REXKRNL_INFO("XNET relay: took over the race as its hub ({})", inet_ntoa(shown));
            successors.clear();
            continue;
          }
          {
            std::lock_guard lock(g_relay_mutex);
            g_successor = next.endpoints;
          }
          if (now - last_successor_join >= kRejoinEvery) {
            last_successor_join = now;  // its own clock: the old host is still asked too (it may come back)
            const auto identity = JoinIdentity();
            for (const auto& at : next.endpoints) SendRaw(at, kJoin, g_address, next.address, 0, 0, identity.data(), identity.size());
          }
        }
      }
    }
    if (got <= 0) continue;
    Header header;
    if (!WithinBudget(from, now)) continue;  // over its budget, or ignored: not even opened
    if (SideChannel(buffer.data(), got, from)) continue;  // a STUN answer, a punch, a meeting point: not race
    if (got > int(kWrap) && buffer[0] == 'F' && buffer[1] == 'W') {
      uint32_t tag = 0;
      std::memcpy(&tag, buffer.data() + 2, 4);
      if (g_hosting) {
        // a helper carrying a stuck player: only from one of my players; then as if from that player
        bool member = false;
        {
          std::lock_guard lock(g_mutex);
          member = std::any_of(g_clients.begin(), g_clients.end(),
                               [&](const Client& c) { return SameEndpoint(c.endpoint, from); });
        }
        if (!member) continue;
        if (!OpenPacket(buffer.data() + kWrap, size_t(got) - kWrap, &header, opened)) continue;
        {
          std::lock_guard lock(g_relay_mutex);
          // a player in the race can't grow this without end with made-up tags
          if (!g_via.count(tag) && g_via.size() >= kMaxCarried) continue;
          g_via[tag] = from;
        }
        HostPacket(header, opened.data(), opened.size(), VirtualEndpoint(tag), size_t(got) - kWrap);
      } else if (SameEndpoint(from, g_host)) {
        // the host's answer for the player I carry: on to them as it is
        sockaddr_in6 to{};
        {
          std::lock_guard lock(g_relay_mutex);
          auto it = g_carry_to.find(tag);
          if (it == g_carry_to.end()) continue;
          to = it->second;
        }
        sendto(g_socket, reinterpret_cast<const char*>(buffer.data() + kWrap), got - int(kWrap), 0,
               reinterpret_cast<const sockaddr*>(&to), sizeof(to));
      }
      continue;
    }
    if (!OpenPacket(buffer.data(), size_t(got), &header, opened)) {  // not sealed for this race: dropped
      SealFailed(from, now);
      continue;
    }
    const uint8_t* payload = opened.data();
    const size_t size = opened.size();
    if (g_hosting) {
      HostPacket(header, payload, size, from, size_t(got));
    } else if (!SameEndpoint(from, g_host) && ![&] {
                 // the successor answering (it took over the race): from now on it is the host
                 std::lock_guard lock(g_relay_mutex);
                 if (std::none_of(g_successor.begin(), g_successor.end(),
                                  [&](const sockaddr_in6& s) { return SameEndpoint(s, from); })) {
                   return false;
                 }
                 g_successor.clear();
                 g_host = from;
                 successors.clear();
                 REXKRNL_INFO("XNET relay: the race moved to another player: joined it");
                 return true;
               }()) {
      // a stuck player's packet (sealed for this race: it opened) while the host has asked me to help: to the host
      bool carry = false;
      uint32_t tag = 0;
      {
        std::lock_guard lock(g_relay_mutex);
        if (now < g_help_until) {
          carry = true;
          auto it = g_carry_tag.find(EndpointKey(from));
          if (it == g_carry_tag.end() && g_carry_tag.size() >= kMaxCarried) {
            carry = false;  // carrying enough already
          } else if (it == g_carry_tag.end()) {
            std::random_device random;
            tag = uint32_t(random()) | 1;
            g_carry_tag[EndpointKey(from)] = tag;
            g_carry_to[tag] = from;
            REXKRNL_INFO("XNET relay: carrying a player who can't reach the host");
          } else {
            tag = it->second;
          }
        }
      }
      if (carry) {
        const auto w = Wrap(tag, buffer.data(), size_t(got));
        sendto(g_socket, reinterpret_cast<const char*>(w.data()), int(w.size()), 0,
               reinterpret_cast<const sockaddr*>(&g_host), sizeof(g_host));
      }
    } else if (SameEndpoint(from, g_host)) {
      last_heard = now;
      warned = false;
      if (header.type == kRelayOrder && REXCVAR_GET(xnet_help_relay)) {
        bool was_helping = false;
        {
          std::lock_guard lock(g_relay_mutex);
          was_helping = now < g_help_until;
          g_help_until = now + std::chrono::minutes(10);
        }
        const std::string at(reinterpret_cast<const char*>(payload), size);
        for (int i = 0; i < 3 && !at.empty(); ++i) Punch(at);  // open my router for the stuck player
        // tell the host where the internet reaches me (it may only know my home network address)
        const std::string mapped = MappedAddress();
        SendRaw(g_host, kRelayOrder, g_address, kHostAddress, 0, 0, mapped.data(), mapped.size());
        if (!was_helping) REXKRNL_INFO("XNET relay: the host asked this game to help players reach it");
      }
      if (g_link.exchange(Link::kConnected) == Link::kConnecting) REXKRNL_INFO("XNET relay: the host is back");
      if (header.type == kWelcome && header.dst != g_address) {
        g_address = header.dst;
        g_generation.fetch_add(1);
      }
      if (header.type == kData) {
        std::lock_guard lock(g_mutex);
        DeliverFramedLocked(ntohs(header.dport), header.src, ntohs(header.sport), payload, size);
      }
      if (header.type == kRoster) {
        // "<address hex> <key hex> <endpoint> [<internet endpoint>]" per line
        std::vector<RosterEntry> roster;
        const std::string text(reinterpret_cast<const char*>(payload), size);
        size_t at = 0;
        while (at < text.size() && roster.size() < kMaxClients) {
          const size_t end = std::min(text.find('\n', at), text.size());
          std::istringstream line(text.substr(at, end - at));
          at = end + 1;
          std::string address, key, endpoint;
          if (!(line >> address >> key) || key.size() != 64) continue;
          RosterEntry e;
          e.address = htonl(uint32_t(std::strtoul(address.c_str(), nullptr, 16)));
          for (size_t i = 0; i < 32; ++i) e.key[i] = uint8_t(std::strtoul(key.substr(2 * i, 2).c_str(), nullptr, 16));
          while (line >> endpoint) {
            const size_t colon = endpoint.rfind(':');
            sockaddr_in6 to{};
            if (colon != std::string::npos &&
                ToEndpoint(endpoint.substr(0, colon), uint16_t(std::atoi(endpoint.c_str() + colon + 1)), &to))
              e.endpoints.push_back(to);
          }
          if (!e.endpoints.empty()) roster.push_back(std::move(e));
        }
        std::lock_guard lock(g_relay_mutex);
        g_roster = std::move(roster);
      }
    }
  }
}

void SetTimeout(Socket s, int ms) {
#if REX_PLATFORM_WIN32
  DWORD value = ms;
#else
  timeval value{};
  value.tv_sec = ms / 1000;
  value.tv_usec = (ms % 1000) * 1000;
#endif
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
}

bool StartHost() {
  // The race secret: as asked for, else 80 random bits (20 hex), which is what a join code carries.
  std::string wanted = REXCVAR_GET(xnet_relay_key);
  if (wanted.empty()) {
    std::random_device random;
    for (int i = 0; i < 5; ++i) wanted += fmt::format("{:04X}", uint16_t(random()));
  }
  SetRaceSecret(wanted);
  sockaddr_in6 at{};
  at.sin6_family = AF_INET6;
  at.sin6_addr = in6addr_any;
  at.sin6_port = htons(uint16_t(REXCVAR_GET(xnet_relay_port)));
  if (bind(g_socket, reinterpret_cast<sockaddr*>(&at), sizeof(at)) != 0) {
    REXKRNL_ERROR("XNET relay: could not open UDP port {}", int(REXCVAR_GET(xnet_relay_port)));
    return false;
  }
  g_hosting = true;
  g_address = kHostAddress;
  REXKRNL_INFO("XNET relay: hosting on UDP port {}", int(REXCVAR_GET(xnet_relay_port)));
  OpenRouterPort(uint16_t(REXCVAR_GET(xnet_relay_port)));
  return true;
}

// port:key:address[,address]: every address is tried, and the first to answer is the host.
bool StartJoin(const std::string& target) {
  const size_t first = target.find(':');
  const size_t second = first == std::string::npos ? first : target.find(':', first + 1);
  if (second == std::string::npos) {
    REXKRNL_ERROR("XNET relay: a join needs port:key:address");
    return false;
  }
  const auto port = uint16_t(std::atoi(target.substr(0, first).c_str()));
  SetRaceSecret(target.substr(first + 1, second - first - 1));
  std::vector<sockaddr_in6> hosts;
  for (size_t at = second + 1; at < target.size();) {
    const size_t end = std::min(target.find(',', at), target.size());
    sockaddr_in6 endpoint;
    if (ToEndpoint(target.substr(at, end - at), port, &endpoint)) hosts.push_back(endpoint);
    at = end + 1;
  }
  if (hosts.empty()) {
    REXKRNL_ERROR("XNET relay: a join needs an address");
    return false;
  }
  sockaddr_in6 at{};
  at.sin6_family = AF_INET6;
  at.sin6_addr = in6addr_any;
  bind(g_socket, reinterpret_cast<sockaddr*>(&at), sizeof(at));
  SetTimeout(g_socket, 250);
  std::vector<uint8_t> buffer(kSealExtra + kFrameExtra + kMaxPayload), opened;
  // Until the host answers or the player changes the setting: the host may simply not have started yet.
  for (int attempt = 0; !g_stop; ++attempt) {
    if (attempt == 24) REXKRNL_WARN("XNET relay: no answer from the host yet, still trying");
    const auto identity = JoinIdentity();
    {
      std::lock_guard lock(g_relay_mutex);
      for (const auto& extra : g_extra_hosts)
        if (std::none_of(hosts.begin(), hosts.end(), [&](const sockaddr_in6& h) { return SameEndpoint(h, extra); }))
          hosts.push_back(extra);
    }
    for (const sockaddr_in6& host : hosts) {
      const bool helper = [&] {
        std::lock_guard lock(g_relay_mutex);
        return std::any_of(g_extra_hosts.begin(), g_extra_hosts.end(),
                           [&](const sockaddr_in6& e) { return SameEndpoint(e, host); });
      }();
      if (REXCVAR_GET(xnet_sim_no_direct) && !helper) continue;  // test: the host can't be reached directly
      SendRaw(host, kJoin, 0, kHostAddress, 0, 0, identity.data(), identity.size());
    }
    sockaddr_in6 from{};
    AddrLen from_len = sizeof(from);
    const int got = recvfrom(g_socket, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0,
                             reinterpret_cast<sockaddr*>(&from), &from_len);
    if (got > 0 && SideChannel(buffer.data(), got, from)) continue;  // a STUN answer, a punch, a meeting point
    if (got <= 0 ||
        std::none_of(hosts.begin(), hosts.end(), [&](const sockaddr_in6& h) { return SameEndpoint(h, from); })) {
      continue;
    }
    Header header;
    if (OpenPacket(buffer.data(), size_t(got), &header, opened) && header.type == kWelcome) {
      {
        std::lock_guard lock(g_relay_mutex);
        g_host = from;
      }
      g_address = header.dst;
      in_addr shown{};
      shown.s_addr = header.dst;
      REXKRNL_INFO("XNET relay: joined as {} over {}", inet_ntoa(shown), IN6_IS_ADDR_V4MAPPED(&from.sin6_addr) ? "IPv4" : "IPv6");
      return true;
    }
  }
  return false;
}

void Run(bool host, const std::string& join) {
  if (!(host ? StartHost() : StartJoin(join))) {
    if (!g_stop) g_link = Link::kFailed;
    return;
  }
  SetTimeout(g_socket, 200);
  g_active = true;
  g_link = Link::kConnected;
  g_generation.fetch_add(1);
  Loop();
}

// Under g_control.
void StopLocked() {
  g_stop = true;
  if (g_worker.joinable()) g_worker.join();
  {
    std::unique_lock life(g_life);
    g_active = false;
    if (g_socket != kNoSocket) rex::net::socket_close(g_socket);
    g_socket = kNoSocket;
    if (g_hosting) CloseRouterPort();  // the port is not left open on the router after hosting
    g_hosting = false;
    g_address = 0;
    g_key_text.clear();
    g_budgets.clear();
  }
  {
    std::lock_guard lock(g_mutex);
    g_clients.clear();
    {
      std::lock_guard relay(g_relay_mutex);
      g_via.clear(), g_carry_to.clear(), g_carry_tag.clear(), g_extra_hosts.clear();
      g_roster.clear(), g_successor.clear();
      g_help_until = {};
    }
    g_queues.clear();
    g_seen.clear();
  }
  g_link = Link::kOff;
  g_generation.fetch_add(1);
}

// Under g_control.
void ApplyLocked() {
  g_applied = true;
  StopLocked();
  const bool host = REXCVAR_GET(xnet_relay_host);
  const std::string join = REXCVAR_GET(xnet_relay_join);
  if (!host && join.empty()) return;
  g_socket = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  if (g_socket == kNoSocket) {
    g_link = Link::kFailed;
    return;
  }
  const int v6_only = 0;  // one socket for IPv4 and IPv6 players
  setsockopt(g_socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6_only), sizeof(v6_only));
#if REX_PLATFORM_WIN32
  // A player who has gone must not turn into errors on the one socket everyone shares.
  BOOL report = FALSE;
  DWORD returned = 0;
  WSAIoctl(g_socket, _WSAIOW(IOC_VENDOR, 12), &report, sizeof(report), nullptr, 0, &returned, nullptr, nullptr);
#endif
  const int size = 1 << 20;
  setsockopt(g_socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&size), sizeof(size));
  setsockopt(g_socket, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&size), sizeof(size));
  g_stop = false;
  g_link = Link::kConnecting;
  g_wait_until = Clock::now() + kFirstWait;
  g_worker = std::thread(Run, host, join);
}

}  // namespace

bool Start() {
  {
    std::lock_guard control(g_control);
    if (!g_applied) ApplyLocked();
  }
  // The first few seconds of a join: the title is about to ask for this player's address.
  while (g_link == Link::kConnecting && !g_active && Clock::now() < g_wait_until.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return g_active;
}

void Apply() {
  std::lock_guard control(g_control);
  ApplyLocked();
}

Link Status() { return g_link; }

uint32_t Generation() { return g_generation; }

void NoteSession(bool opened) {
  if (opened) {
    g_sessions.fetch_add(1);
    return;
  }
  int now = g_sessions.load();
  while (now > 0 && !g_sessions.compare_exchange_weak(now, now - 1)) {
  }
}

bool InSession() { return g_sessions > 0; }

bool Active() { return g_active.load(std::memory_order_relaxed); }

uint32_t Address() { return g_address; }

int Send(uint16_t from_port, uint32_t to_ip, uint16_t to_port, const void* data, size_t size) {
  std::shared_lock life(g_life);
  if (!g_active || size > kMaxPayload) return -1;
  CountPacket('>', from_port, to_port, size);
  DumpPacket('>', to_ip, from_port, to_port, data, size);
  static std::atomic<uint32_t> next_number{std::random_device{}()};
  thread_local std::vector<uint8_t> frame;
  frame.resize(kFrameExtra + size);
  const uint32_t number = htonl(next_number.fetch_add(1));
  std::memcpy(frame.data(), &number, sizeof(number));
  if (size) std::memcpy(frame.data() + kFrameExtra, data, size);
  const int copies = std::clamp(int(REXCVAR_GET(xnet_send_copies)), 1, 3);
  sockaddr_in6 host{};
  if (!g_hosting) {
    std::lock_guard lock(g_relay_mutex);  // the network thread moves it when the race moves to another player
    host = g_host;
  }
  for (int copy = 0; copy < copies; ++copy) {
    if (g_hosting) {
      std::lock_guard lock(g_mutex);
      RouteLocked(nullptr, g_address, to_ip, from_port, to_port, frame.data(), frame.size());
    } else {
      SendRaw(host, kData, g_address, to_ip, from_port, to_port, frame.data(), frame.size());
    }
  }
  return int(size);
}

bool HasData(uint16_t port) {
  std::lock_guard lock(g_mutex);
  const auto queue = g_queues.find(port);
  return queue != g_queues.end() && !queue->second.empty() && queue->second.front().due <= Clock::now();
}

int Receive(uint16_t port, void* buffer, size_t capacity, uint32_t* from_ip, uint16_t* from_port) {
  std::lock_guard lock(g_mutex);
  const auto queue = g_queues.find(port);
  if (queue == g_queues.end() || queue->second.empty() || queue->second.front().due > Clock::now()) return -1;
  const Datagram datagram = std::move(queue->second.front());
  queue->second.pop_front();
  const size_t size = std::min(capacity, datagram.data.size());
  if (size) std::memcpy(buffer, datagram.data.data(), size);
  if (from_ip) *from_ip = datagram.from_ip;
  if (from_port) *from_port = datagram.from_port;
  return int(size);
}

uint16_t EphemeralPort() {
  uint16_t port = g_next_port.fetch_add(1);
  if (port < 49152) {
    g_next_port = 49153;
    port = 49152;
  }
  return port;
}

std::string HostKey() {
  std::shared_lock life(g_life);
  return g_hosting ? g_key_text : std::string();
}

bool Flooded() { return Clock::now() < g_flooded_until.load(); }

void AskPublicAddress(const std::string& stun_server) {
  const size_t colon = stun_server.rfind(':');
  if (colon == std::string::npos || g_socket == kNoSocket) return;
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  if (getaddrinfo(stun_server.substr(0, colon).c_str(), stun_server.substr(colon + 1).c_str(), &hints, &res) != 0 ||
      !res) {
    return;
  }
  sockaddr_in6 to{};
  to.sin6_family = AF_INET6;
  to.sin6_port = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_port;
  to.sin6_addr.s6_addr[10] = 0xFF, to.sin6_addr.s6_addr[11] = 0xFF;  // IPv4 on the dual-stack socket
  std::memcpy(&to.sin6_addr.s6_addr[12], &reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr, 4);
  freeaddrinfo(res);
  uint8_t req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};  // RFC 5389 Binding Request
  {
    std::lock_guard lock(g_mapped_mutex);
    std::random_device random;
    for (auto& b : g_stun_id) b = uint8_t(random());
    std::copy(g_stun_id.begin(), g_stun_id.end(), req + 8);
  }
  sendto(g_socket, reinterpret_cast<const char*>(req), sizeof(req), 0, reinterpret_cast<const sockaddr*>(&to),
         sizeof(to));
}

std::vector<std::string> OrderRelayTo(const HelperCheck& may_help, const std::string& joiner_address) {
  if (!g_hosting) return {};
  sockaddr_in6 helper{};
  uint32_t address = 0;
  std::string mapped;
  {
    std::lock_guard lock(g_mutex);
    // the player heard from most recently (a real one, not one already carried, and one allowed to help)
    const Client* best = nullptr;
    uint32_t tag = 0;
    for (const Client& c : g_clients)
      if (!IsVirtual(c.endpoint, &tag) && (!may_help || may_help(c.key.data())) &&
          (!best || c.last_heard > best->last_heard)) {
        best = &c;
      }
    if (!best) return {};
    helper = best->endpoint;
    address = best->address;
    mapped = best->mapped;
  }
  SendRaw(helper, kRelayOrder, kHostAddress, address, 0, 0, joiner_address.data(), joiner_address.size());
  std::vector<std::string> out{EndpointText(helper)};
  if (!mapped.empty() && mapped != out.front()) out.push_back(mapped);
  return out;
}

std::string OrderRelay(const std::string& joiner_address) {
  const auto at = OrderRelayTo(nullptr, joiner_address);
  return at.empty() ? std::string() : at.front();
}

void AddHostRoute(const std::string& address_port) {
  const size_t colon = address_port.rfind(':');
  if (colon == std::string::npos) return;
  std::string ip = address_port.substr(0, colon);
  if (ip.size() > 2 && ip.front() == '[') ip = ip.substr(1, ip.size() - 2);
  sockaddr_in6 to{};
  if (!ToEndpoint(ip, uint16_t(std::atoi(address_port.c_str() + colon + 1)), &to)) return;
  std::lock_guard lock(g_relay_mutex);
  for (const auto& e : g_extra_hosts)
    if (SameEndpoint(e, to)) return;
  g_extra_hosts.push_back(to);
  REXKRNL_INFO("XNET relay: trying the host through another player");
}

void SetSideHandler(SideHandler handler) {
  std::lock_guard lock(g_side_mutex);
  g_side_handler = std::move(handler);
}

void SendSide(const std::string& address_port, const std::string& message) {
  const size_t colon = address_port.rfind(':');
  if (colon == std::string::npos || g_socket == kNoSocket || message.size() > 1200) return;
  std::string ip = address_port.substr(0, colon);
  if (ip.size() > 2 && ip.front() == '[') ip = ip.substr(1, ip.size() - 2);
  sockaddr_in6 to{};
  if (!ToEndpoint(ip, uint16_t(std::atoi(address_port.c_str() + colon + 1)), &to)) return;
  sendto(g_socket, message.data(), int(message.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
}

int PlayerCount() {
  if (!g_hosting) return 0;
  std::lock_guard lock(g_mutex);
  return 1 + int(g_clients.size());
}

bool InRoster(const uint8_t public_key[32]) {
  std::lock_guard lock(g_relay_mutex);
  return std::any_of(g_roster.begin(), g_roster.end(),
                     [&](const RosterEntry& e) { return std::memcmp(e.key.data(), public_key, 32) == 0; });
}

std::string MappedAddress() {
  std::lock_guard lock(g_mapped_mutex);
  return g_mapped;
}

void Punch(const std::string& address_port) {
  sockaddr_in6 to{};
  const size_t colon = address_port.rfind(':');
  if (colon == std::string::npos || g_socket == kNoSocket) return;
  if (!ToEndpoint(address_port.substr(0, colon), uint16_t(std::atoi(address_port.c_str() + colon + 1)), &to)) return;
  sendto(g_socket, reinterpret_cast<const char*>(kPunch), sizeof(kPunch), 0, reinterpret_cast<const sockaddr*>(&to),
         sizeof(to));
  g_punched_at = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

void SetJoinSigner(JoinSigner signer) {
  std::lock_guard lock(g_join_mutex);
  g_join_signer = std::move(signer);
}

void SetJoinAdmission(JoinAdmission admission) {
  std::lock_guard lock(g_join_mutex);
  g_join_admission = std::move(admission);
}

}  // namespace rex::system::tunnel
