// The relay's port on the host's router, by UPnP: see RouterStatus in xnet_tunnel.h. Only ever this one UDP port, never
// replacing a mapping someone else has; the lease runs out by itself if the game is gone.
#include <rex/system/xnet_tunnel.h>

#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include <WinSock2.h>
#include <WS2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/net/socket.h>

REXCVAR_DEFINE_BOOL(xnet_relay_upnp, true, "Kernel", "Network play: a hosting game asks the router to open its port");
REXCVAR_DEFINE_STRING(xnet_relay_upnp_gateway, "", "Kernel",
                      "Network play: the router's UPnP description URL, instead of searching for it (tests)");

namespace rex::system::tunnel {
namespace {

#if REX_PLATFORM_WIN32
using Socket = SOCKET;
constexpr Socket kNoSocket = INVALID_SOCKET;
#else
using Socket = int;
constexpr Socket kNoSocket = -1;
#endif

constexpr uint32_t kLeaseSeconds = 3600;
constexpr auto kRenewEvery = std::chrono::minutes(30);

std::atomic<RouterPort> g_status{RouterPort::kNotHosting};
std::mutex g_public_mutex;
std::string g_public_address;

void SetTimeouts(Socket s, int ms) {
#if REX_PLATFORM_WIN32
  DWORD value = ms;
#else
  timeval value{};
  value.tv_sec = ms / 1000;
  value.tv_usec = (ms % 1000) * 1000;
#endif
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&value), sizeof(value));
}

struct Url {
  std::string host;
  uint16_t port = 80;
  std::string path = "/";
};

std::optional<Url> ParseUrl(std::string_view text) {
  constexpr std::string_view kScheme = "http://";
  if (text.substr(0, kScheme.size()) != kScheme) return std::nullopt;
  text.remove_prefix(kScheme.size());
  const size_t slash = text.find('/');
  std::string_view authority = text.substr(0, slash);
  Url url;
  if (slash != std::string_view::npos) url.path = std::string(text.substr(slash));
  const size_t colon = authority.find(':');
  url.host = std::string(authority.substr(0, colon));
  if (colon != std::string_view::npos) url.port = uint16_t(std::atoi(std::string(authority.substr(colon + 1)).c_str()));
  return url;
}

std::string Resolve(const std::string& base, const std::string& reference) {
  if (reference.rfind("http://", 0) == 0) return reference;
  const auto url = ParseUrl(base);
  if (!url) return reference;
  const std::string root = fmt::format("http://{}:{}", url->host, url->port);
  if (!reference.empty() && reference[0] == '/') return root + reference;
  return root + url->path.substr(0, url->path.rfind('/') + 1) + reference;
}

// An HTTP exchange: the status and the body.
std::pair<int, std::string> Http(const Url& url, const std::string& request) {
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(url.port);
  if (inet_pton(AF_INET, url.host.c_str(), &to.sin_addr) != 1) return {0, {}};
  const Socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kNoSocket) return {0, {}};
  SetTimeouts(s, 4000);
  std::string reply;
  if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 &&
      send(s, request.data(), int(request.size()), 0) == int(request.size())) {
    char buffer[4096];
    for (;;) {
      const int got = recv(s, buffer, sizeof(buffer), 0);
      if (got <= 0 || reply.size() > 256 * 1024) break;
      reply.append(buffer, size_t(got));
    }
  }
  rex::net::socket_close(s);
  const size_t space = reply.find(' ');
  const size_t body = reply.find("\r\n\r\n");
  if (space == std::string::npos || body == std::string::npos) return {0, {}};
  return {std::atoi(reply.c_str() + space + 1), reply.substr(body + 4)};
}

// The text of the first <name> (with any namespace prefix) in `xml`.
std::string Field(std::string_view xml, std::string_view name) {
  for (size_t at = xml.find('<'); at != std::string_view::npos; at = xml.find('<', at + 1)) {
    size_t tag = at + 1;
    const size_t end = xml.find_first_of("> ", tag);
    if (end == std::string_view::npos) break;
    std::string_view found = xml.substr(tag, end - tag);
    if (const size_t colon = found.find(':'); colon != std::string_view::npos) found.remove_prefix(colon + 1);
    if (found != name) continue;
    const size_t open = xml.find('>', at);
    const size_t close = open == std::string_view::npos ? open : xml.find('<', open);
    if (close == std::string_view::npos) break;
    return std::string(xml.substr(open + 1, close - open - 1));
  }
  return {};
}

std::string LocalIp() {
  const Socket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == kNoSocket) return {};
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(9);
  inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);  // nothing is sent: this asks which adapter routes out
  std::string text;
  if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0) {
    sockaddr_in me{};
#if REX_PLATFORM_WIN32
    int size = sizeof(me);
#else
    socklen_t size = sizeof(me);
#endif
    getsockname(s, reinterpret_cast<sockaddr*>(&me), &size);
    char buffer[INET_ADDRSTRLEN] = {};
    if (inet_ntop(AF_INET, &me.sin_addr, buffer, sizeof(buffer))) text = buffer;
  }
  rex::net::socket_close(s);
  return text;
}

std::vector<std::string> Discover(const std::string& local) {
  std::vector<std::string> locations;
  const Socket s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == kNoSocket) return locations;
  sockaddr_in at{};
  at.sin_family = AF_INET;
  inet_pton(AF_INET, local.c_str(), &at.sin_addr);
  bind(s, reinterpret_cast<sockaddr*>(&at), sizeof(at));
  setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&at.sin_addr), sizeof(at.sin_addr));
  SetTimeouts(s, 900);
  sockaddr_in group{};
  group.sin_family = AF_INET;
  group.sin_port = htons(1900);
  inet_pton(AF_INET, "239.255.255.250", &group.sin_addr);
  for (int round = 0; round < 3 && locations.empty(); ++round) {
    const std::string search =
        "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
        "ST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n\r\n";
    sendto(s, search.data(), int(search.size()), 0, reinterpret_cast<sockaddr*>(&group), sizeof(group));
    char buffer[2048];
    for (;;) {
      const int got = recv(s, buffer, sizeof(buffer) - 1, 0);
      if (got <= 0) break;
      buffer[got] = 0;
      std::string reply(buffer);
      std::string lower = reply;
      for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
      const size_t key = lower.find("\nlocation:");
      if (key == std::string::npos) continue;
      const size_t start = reply.find_first_not_of(' ', key + 10);
      const size_t end = reply.find('\r', start);
      if (start != std::string::npos && end != std::string::npos) locations.push_back(reply.substr(start, end - start));
    }
  }
  rex::net::socket_close(s);
  return locations;
}

struct Gateway {
  Url control;
  std::string service;
};

std::optional<Gateway> ReadGateway(const std::string& location) {
  const auto url = ParseUrl(location);
  if (!url) return std::nullopt;
  const auto [status, xml] = Http(*url, fmt::format("GET {} HTTP/1.0\r\nHost: {}:{}\r\nConnection: close\r\n\r\n",
                                                    url->path, url->host, url->port));
  if (status != 200) return std::nullopt;
  std::string base = Field(xml, "URLBase");
  if (base.empty()) base = location;
  for (const std::string_view wanted : {"WANIPConnection", "WANPPPConnection"}) {
    for (size_t at = xml.find("<service>"); at != std::string::npos; at = xml.find("<service>", at + 1)) {
      const size_t end = xml.find("</service>", at);
      if (end == std::string::npos) break;
      const std::string_view block = std::string_view(xml).substr(at, end - at);
      const std::string type = Field(block, "serviceType");
      if (type.find(wanted) == std::string::npos) continue;
      const auto control = ParseUrl(Resolve(base, Field(block, "controlURL")));
      if (control) return Gateway{*control, type};
    }
  }
  return std::nullopt;
}

std::pair<int, std::string> Soap(const Gateway& gateway, std::string_view action, const std::string& arguments) {
  const std::string body = fmt::format(
      "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
      "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:{0} xmlns:u=\"{1}\">{2}</u:{0}>"
      "</s:Body></s:Envelope>",
      action, gateway.service, arguments);
  return Http(gateway.control,
              fmt::format("POST {} HTTP/1.0\r\nHost: {}:{}\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
                          "SOAPAction: \"{}#{}\"\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                          gateway.control.path, gateway.control.host, gateway.control.port, gateway.service, action,
                          body.size(), body));
}

std::string Entry(uint16_t port) {
  return fmt::format("<NewRemoteHost></NewRemoteHost><NewExternalPort>{}</NewExternalPort><NewProtocol>UDP</NewProtocol>",
                     port);
}

bool AddMapping(const Gateway& gateway, uint16_t port, const std::string& local, uint32_t lease, int* error) {
  const auto [status, xml] = Soap(
      gateway, "AddPortMapping",
      fmt::format("{}<NewInternalPort>{}</NewInternalPort><NewInternalClient>{}</NewInternalClient><NewEnabled>1"
                  "</NewEnabled><NewPortMappingDescription>Game relay</NewPortMappingDescription>"
                  "<NewLeaseDuration>{}</NewLeaseDuration>",
                  Entry(port), port, local, lease));
  if (error) *error = std::atoi(Field(xml, "errorCode").c_str());
  return status == 200;
}

// An address the internet can't reach directly: the router is itself behind another one.
bool SharedAddress(const std::string& text) {
  in_addr address{};
  if (inet_pton(AF_INET, text.c_str(), &address) != 1) return false;
  const uint32_t ip = ntohl(address.s_addr);
  return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 22) == (0x64400000u >> 22);
}

std::mutex g_kept_mutex;
Gateway g_kept;
uint16_t g_kept_port = 0;
bool g_kept_valid = false;
std::atomic<uint32_t> g_mapping_generation{0};

void OpenPort(uint16_t port) {
  g_status = RouterPort::kOpening;
  const std::string local = LocalIp();
  std::vector<std::string> locations;
  if (const std::string wanted = REXCVAR_GET(xnet_relay_upnp_gateway); !wanted.empty()) {
    locations.push_back(wanted);
  } else if (!local.empty()) {
    locations = Discover(local);
  }
  std::optional<Gateway> gateway;
  for (const std::string& location : locations) {
    gateway = ReadGateway(location);
    if (gateway) break;
  }
  if (!gateway) {
    REXKRNL_INFO("XNET relay: no UPnP router answered");
    g_status = RouterPort::kNoRouter;
    return;
  }
  const std::string external = Field(Soap(*gateway, "GetExternalIPAddress", "").second, "NewExternalIPAddress");
  const auto [held_status, held] = Soap(*gateway, "GetSpecificPortMappingEntry", Entry(port));
  const std::string holder = held_status == 200 ? Field(held, "NewInternalClient") : std::string();
  if (!holder.empty() && holder != local) {
    REXKRNL_WARN("XNET relay: the router's port {} is already another device's", port);
    g_status = RouterPort::kRefused;
    return;
  }
  uint32_t lease = kLeaseSeconds;
  int error = 0;
  bool added = AddMapping(*gateway, port, local, lease, &error);
  if (!added && error == 725) {  // OnlyPermanentLeasesSupported
    lease = 0;
    added = AddMapping(*gateway, port, local, lease, &error);
  }
  if (!added) {
    REXKRNL_WARN("XNET relay: the router refused the port (error {})", error);
    g_status = RouterPort::kRefused;
    return;
  }
  {
    std::lock_guard lock(g_public_mutex);
    g_public_address = external;
  }
  const bool shared = external.empty() || SharedAddress(external);
  g_status = shared ? RouterPort::kSharedAddress : RouterPort::kOpen;
  REXKRNL_INFO("XNET relay: router port {} {}", port, shared ? "open, but behind a shared address" : "open");
  static bool exit_hook = false;
  const uint32_t generation = g_mapping_generation.load();
  {
    std::lock_guard lock(g_kept_mutex);
    g_kept = *gateway;
    g_kept_port = port;
    g_kept_valid = true;
  }
  if (!exit_hook) {
    exit_hook = true;
    std::atexit([] { CloseRouterPort(); });
  }
  if (lease == 0) return;
  // renewed while this hosting lasts; CloseRouterPort ends it
  for (;;) {
    std::this_thread::sleep_for(kRenewEvery);
    if (g_mapping_generation.load() != generation) return;
    AddMapping(*gateway, port, local, lease, nullptr);
  }
}

}  // namespace

void CloseRouterPort() {
  g_mapping_generation.fetch_add(1);
  Gateway gateway;
  uint16_t port = 0;
  {
    std::lock_guard lock(g_kept_mutex);
    if (!g_kept_valid) return;
    gateway = g_kept;
    port = g_kept_port;
    g_kept_valid = false;
  }
  Soap(gateway, "DeletePortMapping", Entry(port));
  g_status = RouterPort::kNotHosting;
  REXKRNL_INFO("XNET relay: router port {} closed", port);
}

void OpenRouterPort(uint16_t port) {
  if (!REXCVAR_GET(xnet_relay_upnp)) {
    g_status = RouterPort::kNoRouter;
    return;
  }
  // Hosting again in the same run: a port already open (and being renewed) stays as it is.
  const RouterPort now = g_status;
  if (now == RouterPort::kOpening || now == RouterPort::kOpen || now == RouterPort::kSharedAddress) return;
  g_status = RouterPort::kOpening;
  std::thread([port] { OpenPort(port); }).detach();
}

RouterPort RouterStatus() { return g_status; }

std::string PublicAddress() {
  std::lock_guard lock(g_public_mutex);
  return g_public_address;
}

}  // namespace rex::system::tunnel
