/**
 * @file        system/xnet_tunnel.h
 * @brief       The race tunnel: network play without a VPN.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

// Network play without a VPN: one player's game is the relay. Each player gets a private virtual address (10.77.0.x) and
// all of the title's UDP goes over a single socket to the host, who passes it on. Only the host needs a reachable port.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rex::system::tunnel {

// Starts the relay or joins one, as xnet_relay_host / xnet_relay_join ask, if nothing has yet. A join may wait a few
// seconds for the host, and goes on trying after that. True while the tunnel is in use.
bool Start();
bool Active();

// Stops what is running and starts what the cvars now ask for. Takes up to a quarter of a second: not on a frame.
void Apply();

enum class Link { kOff, kConnecting, kConnected, kFailed };
Link Status();

// Changes whenever this player's address or the tunnel does: whoever holds a socket opens it again.
uint32_t Generation();

// The title's sessions. The tunnel must not change under one.
void NoteSession(bool opened);
bool InSession();

// This player's virtual address (network order).
uint32_t Address();

// A datagram from this player's `from_port` to a virtual address (or the broadcast address). Returns `size`, or -1.
int Send(uint16_t from_port, uint32_t to_ip, uint16_t to_port, const void* data, size_t size);

// Datagrams waiting for a port. Receive returns the size copied, or -1 when there are none.
bool HasData(uint16_t port);
int Receive(uint16_t port, void* buffer, size_t capacity, uint32_t* from_ip, uint16_t* from_port);

// A port of the tunnel for a short exchange (the lobby search).
uint16_t EphemeralPort();

// The host's key, for a join code ("" when not hosting).
std::string HostKey();

// Who may join (the title's friends): a join carries the player's public key and a signature over
// 'rex-join' + the race's id (a hash of the race secret). The joining game signs (false: no identity, the join
// goes unsigned); the host admits (false: turned away). With no admission set, anyone holding the race secret
// gets in.
using JoinSigner = std::function<bool(const uint8_t* message, size_t size, uint8_t public_key[32], uint8_t signature[64])>;
using JoinAdmission = std::function<bool(const uint8_t public_key[32], const uint8_t* message, size_t size,
                                         const uint8_t signature[64])>;
void SetJoinSigner(JoinSigner signer);
void SetJoinAdmission(JoinAdmission admission);

// The host's port is being flooded (many packets dropped in the last few seconds); stays true 30 s after.
bool Flooded();

// The relay's port on the host's router (UPnP). kSharedAddress: open, but the router is itself behind another one (a
// provider's CGNAT, a second router), so players outside can't reach it.
enum class RouterPort { kNotHosting, kOpening, kOpen, kNoRouter, kRefused, kSharedAddress };
RouterPort RouterStatus();
// The router's public address, once it has told it ("" before).
std::string PublicAddress();

// Hole punching (friends behind routers that open no port). AskPublicAddress sends a STUN request from the race
// socket ("host:port" of a STUN server); the tunnel spots the answer among race packets and MappedAddress then gives
// the race socket's address as the internet sees it ("1.2.3.4:5678", IPv4), or "" until then. Punch sends a few
// small packets from the race socket to a player's address, so this side's router lets that player's packets in.
void AskPublicAddress(const std::string& stun_server);
std::string MappedAddress();
void Punch(const std::string& address_port);

// The friend relay (a player who can't reach the host goes through another player in the race).
// Host: OrderRelay asks one of its players (one with xnet_help_relay on) to carry a stuck player at joiner_address
// (their race socket's internet address, for the helper's punch); it gives the helper's address as the host sees it
// ("ip:port"), or "" when nobody can help. The helper passes the stuck player's sealed packets to the host and back
// (only packets sealed for this race). Joiner: AddHostRoute adds another way to the host (the helper) while joining.
std::string OrderRelay(const std::string& joiner_address);
// The same, from the players may_help allows (by the public key their join was signed with; null: anyone): the
// helper's addresses ("ip:port": as the host sees it, then as the internet does when it differs), or none. The order
// lasts 10 minutes: renew it to keep a helper ready (a hidden host's join code points at it).
using HelperCheck = std::function<bool(const uint8_t public_key[32])>;
std::vector<std::string> OrderRelayTo(const HelperCheck& may_help, const std::string& joiner_address);
void AddHostRoute(const std::string& address_port);

// Host migration: the key was in the race when its host last sent the roster (a game that took over the race
// lets these players back in even when they aren't its friends).
bool InRoster(const uint8_t public_key[32]);

// Meeting points: small text messages ("MP1 ...") between the race socket and a meeting point, so the meeting
// point sees the address other players reach the race at. SendSide sends one from the race socket ("ip:port" or
// "[ipv6]:port"); the handler gets each one arriving there (its sender as "ip:port", the whole message), on the
// tunnel's thread: keep it short. PlayerCount: the race's players while hosting (this game included), else 0.
using SideHandler = std::function<void(const std::string& from, const std::string& message)>;
void SetSideHandler(SideHandler handler);
void SendSide(const std::string& address_port, const std::string& message);
int PlayerCount();

// Asks the router, in the background (xnet_upnp.cpp).
void OpenRouterPort(uint16_t port);
// Removes the router mapping now (hosting stopped); also done at exit.
void CloseRouterPort();

}  // namespace rex::system::tunnel
