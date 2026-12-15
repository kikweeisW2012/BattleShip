/*
 * Online VS Mode, automatic.
 *
 * How it plays: there is no online menu. Once the player enters VS Mode, the
 * instance finds another instance in the background and relays both pads, so
 * both machines run the same VS Mode screens, like one console with two
 * controllers. Before VS Mode is entered, each window stays local.
 *
 * Two ways to pair, tried in this order:
 *   1. Same-machine channel: a small file (netplay.channel) next to the exe
 *      that both instances open at the same time. No network permission and
 *      no sockets are needed, so two windows on one PC always pair.
 *   2. LAN discovery: multicast/broadcast probes on UDP 25999 for another PC.
 *
 * Both use the lower instance id as the host, and the VS battle then runs on
 * the engine's own peer transport (sys/netpeer.c) with the tick-0 barrier.
 */

#include "Netplay.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "port_log.h"

/* Decomp C surface used by this module. */
extern "C" {
int syNetPeerStartOnlineSession(int local_player, int remote_player, const char *bind_address,
                                const char *peer_address, int is_host, unsigned int input_delay);
int syNetPeerIsOnlineSessionActive(void);
void syNetPeerStopOnlineSession(void);
void syNetInputGetLocalPad(unsigned short *out_buttons, signed char *out_stick_x, signed char *out_stick_y);
void syNetInputSetLocalPadDevice(int device);
void syNetInputSetRelayPad(int device, unsigned short buttons, signed char stick_x, signed char stick_y);
void syUtilsSetRandomSeed(int seed);
}

namespace ssb64::netplay {
namespace {

#ifdef _WIN32
using Socket = SOCKET;
using SockLen = int;
constexpr Socket kBadSocket = INVALID_SOCKET;
#else
using Socket = int;
using SockLen = socklen_t;
constexpr Socket kBadSocket = -1;
#endif

constexpr unsigned short kDiscoveryPort = 25999;
constexpr const char *kDiscoveryGroup = "239.255.64.64";
constexpr unsigned short kHostGamePort = 26000;
constexpr unsigned short kClientGamePort = 26001;
constexpr unsigned short kHostRelayPort = 26010;
constexpr unsigned short kClientRelayPort = 26011;
constexpr unsigned short kProtocolVersion = 1;
constexpr int kProbeIntervalFrames = 15;
constexpr int kProbeBytes = 12;
constexpr int kRelayBytes = 20;
/* No input-delay label: the battle holds each tick until the peer's frame for
 * that same tick is here (see syNetPeerWaitForRemoteTick), so both machines
 * apply every seat's buttons on the same tick. */
constexpr int kInputDelayFrames = 0;

/* Same-machine channel: header plus two 32-byte slots. Both instances map the
 * same file in the game folder, so no socket and no firewall rule is needed. */
constexpr const char *kChannelPath = "netplay.channel";
constexpr int kChannelBytes = 8 + 2 * 32;
constexpr int kSlotBase = 8;
constexpr int kSlotSize = 32;
constexpr int kSlotOffsetId = 0;
constexpr int kSlotOffsetHeartbeat = 4;
constexpr int kSlotOffsetSeed = 8;
constexpr int kSlotOffsetButtons = 12;
constexpr int kSlotOffsetStickX = 14;
constexpr int kSlotOffsetStickY = 15;
constexpr int kSlotOffsetFighter = 16;
constexpr int kSlotOffsetReady = 17;
constexpr int kRelayOffsetReady = 19;
constexpr int kChannelStaleSeconds = 10;
/* A paired peer that sends nothing for three seconds is gone. */
constexpr unsigned kPeerTimeoutFrames = 180;

/* Starter stage pool, same order the local VS random picker uses. Values are
 * nGRKind: Castle 0, Sector 1, Jungle 2, Zebes 3, Hyrule 4, Yoster 5,
 * Pupupu 6, Yamabuki 7, Last 16, Metal 13, Zako 14. */
constexpr int kStagePool[] = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 13, 14 };
constexpr int kStagePoolCount = static_cast<int>(sizeof(kStagePool) / sizeof(kStagePool[0]));

bool sNetStackReady = false;
/* Online is opt-in: only the VS Mode "Online" choice turns pairing on. */
bool sOnlineMode = false;
bool sChannelTried = false;
unsigned sInstanceId = 0;
unsigned sFrameCount = 0;

bool sPaired = false;
bool sPairOverChannel = false;
bool sIsHost = false;
unsigned sRemoteId = 0;
int sSharedSeed = 0;
/* Fighter + 1, 0 while this machine has not confirmed a fighter yet. */
unsigned sLocalFighter = 0;
unsigned sRemoteFighter = 0;
bool sLocalReady = false;
bool sRemoteReady = false;
bool sPeerLostEvent = false;
bool sReturnToOnlineAfterBattle = false;
unsigned sPeerLastActivityFrame = 0;

FILE *sChannelFile = nullptr;
int sSlot = -1;
int sPeerSlot = -1;
unsigned sPeerHeartbeat = 0;
int sPeerHeartbeatChanges = 0;
bool sPeerAlive = false;

Socket sListenSocket = kBadSocket;
Socket sAnnounceSocket = kBadSocket;
Socket sRelaySocket = kBadSocket;
sockaddr_in sPeerAddress{};
sockaddr_in sRelayTarget{};

bool sHasRemotePad = false;
unsigned short sRemoteButtons = 0;
signed char sRemoteStickX = 0;
signed char sRemoteStickY = 0;

/* ── small helpers ───────────────────────────────────────────────────────── */

void WriteU16(unsigned char *buffer, unsigned short value) {
    buffer[0] = static_cast<unsigned char>((value >> 8) & 0xFF);
    buffer[1] = static_cast<unsigned char>(value & 0xFF);
}

void WriteU32(unsigned char *buffer, unsigned value) {
    buffer[0] = static_cast<unsigned char>((value >> 24) & 0xFF);
    buffer[1] = static_cast<unsigned char>((value >> 16) & 0xFF);
    buffer[2] = static_cast<unsigned char>((value >> 8) & 0xFF);
    buffer[3] = static_cast<unsigned char>(value & 0xFF);
}

unsigned ReadU16(const unsigned char *buffer) {
    return (static_cast<unsigned>(buffer[0]) << 8) | static_cast<unsigned>(buffer[1]);
}

unsigned ReadU32(const unsigned char *buffer) {
    return (static_cast<unsigned>(buffer[0]) << 24) | (static_cast<unsigned>(buffer[1]) << 16) |
           (static_cast<unsigned>(buffer[2]) << 8) | static_cast<unsigned>(buffer[3]);
}

bool HasMagic(const unsigned char *packet) {
    return (packet[0] == 'S') && (packet[1] == 'S') && (packet[2] == '6') && (packet[3] == '4');
}

/* Each instance needs its own id: probes carrying the same id are ignored as
 * self-echoes, so two instances that inherited one id would never pair. */
unsigned MakeInstanceId() {
    std::uint64_t seed =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
    seed ^= static_cast<std::uint64_t>(_getpid()) * 0x9E3779B97F4A7C15ULL;
#else
    seed ^= static_cast<std::uint64_t>(getpid()) * 0x9E3779B97F4A7C15ULL;
#endif
    seed ^= seed >> 33;
    seed *= 0xFF51AFD7ED558CCDULL;
    seed ^= seed >> 33;
    unsigned id = static_cast<unsigned>(seed & 0x7FFFFFFFU);
    return (id != 0) ? id : 1U;
}

unsigned MakeSeed() {
    unsigned seed = static_cast<unsigned>(
        std::chrono::steady_clock::now().time_since_epoch().count() & 0x7FFFFFFFU);
    return (seed != 0) ? seed : 1U;
}

void CloseSocketHandle(Socket socket) {
#ifdef _WIN32
    if (socket != kBadSocket) {
        closesocket(socket);
    }
#else
    if (socket != kBadSocket) {
        close(socket);
    }
#endif
}

bool EnsureNetStack() {
    if (sNetStackReady) {
        return true;
    }
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        return false;
    }
#endif
    sNetStackReady = true;
    return true;
}

/* Everything here runs inside the game frame, so no socket may ever wait for
 * a packet: a blocking recvfrom stops the whole game. */
bool SetNonBlocking(Socket socket) {
#ifdef _WIN32
    u_long nonblocking = 1;
    return ioctlsocket(socket, FIONBIO, &nonblocking) == 0;
#else
    int flags = fcntl(socket, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

/* ── same-machine channel ────────────────────────────────────────────────── */

int SlotBase(int slot) {
    return kSlotBase + (slot * kSlotSize);
}

bool ReadChannel(unsigned char *buffer) {
    if (sChannelFile == nullptr) {
        return false;
    }
    if (std::fseek(sChannelFile, 0, SEEK_SET) != 0) {
        return false;
    }
    std::memset(buffer, 0, kChannelBytes);
    size_t got = std::fread(buffer, 1, kChannelBytes, sChannelFile);
    std::fflush(sChannelFile);
    return got == static_cast<size_t>(kChannelBytes);
}

void ResetChannelContent() {
    unsigned char buffer[kChannelBytes];
    std::memset(buffer, 0, sizeof(buffer));
    WriteU32(buffer, 0x53533634U); /* "SS64" */
    WriteU32(buffer + 4, kProtocolVersion);
    std::fseek(sChannelFile, 0, SEEK_SET);
    std::fwrite(buffer, 1, sizeof(buffer), sChannelFile);
    std::fflush(sChannelFile);
}

void WriteChannelSlot(unsigned short buttons, signed char stick_x, signed char stick_y) {
    unsigned char slot[kSlotSize];
    const int base = SlotBase(sSlot);

    if ((sChannelFile == nullptr) || (sSlot < 0)) {
        return;
    }
    std::memset(slot, 0, sizeof(slot));
    WriteU32(slot + kSlotOffsetId, sInstanceId);
    WriteU32(slot + kSlotOffsetHeartbeat, sFrameCount);
    WriteU32(slot + kSlotOffsetSeed, static_cast<unsigned>(sSharedSeed));
    WriteU16(slot + kSlotOffsetButtons, buttons);
    slot[kSlotOffsetStickX] = static_cast<unsigned char>(stick_x);
    slot[kSlotOffsetStickY] = static_cast<unsigned char>(stick_y);
    slot[kSlotOffsetFighter] = static_cast<unsigned char>(sLocalFighter & 0xFF);
    slot[kSlotOffsetReady] = sLocalReady ? 1 : 0;

    if (std::fseek(sChannelFile, base, SEEK_SET) != 0) {
        return;
    }
    std::fwrite(slot, 1, sizeof(slot), sChannelFile);
    std::fflush(sChannelFile);
}

bool ChannelFileIsStale() {
    struct stat info;
    if (stat(kChannelPath, &info) != 0) {
        return true;
    }
    return (std::time(nullptr) - static_cast<long>(info.st_mtime)) > kChannelStaleSeconds;
}

/* Opens the channel and claims one of the two slots. Returns false when two
 * other players already own it, in which case only LAN discovery remains. */
bool OpenChannel() {
    unsigned char buffer[kChannelBytes];

    if (ChannelFileIsStale()) {
        std::remove(kChannelPath);
    }
#ifdef _WIN32
    sChannelFile = _fsopen(kChannelPath, "r+b", _SH_DENYNO);
    if (sChannelFile == nullptr) {
        sChannelFile = _fsopen(kChannelPath, "w+b", _SH_DENYNO);
        if (sChannelFile != nullptr) {
            ResetChannelContent();
        }
    }
#else
    sChannelFile = std::fopen(kChannelPath, "r+b");
    if (sChannelFile == nullptr) {
        sChannelFile = std::fopen(kChannelPath, "w+b");
        if (sChannelFile != nullptr) {
            ResetChannelContent();
        }
    }
#endif
    if (sChannelFile == nullptr) {
        port_log("netplay: channel file unavailable\n");
        return false;
    }
    if ((ReadChannel(buffer) == false) || (ReadU32(buffer) != 0x53533634U)) {
        ResetChannelContent();
        ReadChannel(buffer);
    }

    /* Claim slot 0 first, then check who won the race: both instances write
     * their id there, so the loser sees the winner's id and takes slot 1. */
    if (ReadU32(buffer + SlotBase(0)) == 0) {
        unsigned char id_only[kSlotSize];
        std::memset(id_only, 0, sizeof(id_only));
        WriteU32(id_only, sInstanceId);
        std::fseek(sChannelFile, SlotBase(0), SEEK_SET);
        std::fwrite(id_only, 1, sizeof(id_only), sChannelFile);
        std::fflush(sChannelFile);
        ReadChannel(buffer);
    }
    if (ReadU32(buffer + SlotBase(0)) == sInstanceId) {
        sSlot = 0;
        sPeerSlot = 1;
    } else if ((ReadU32(buffer + SlotBase(1)) == 0) || (ReadU32(buffer + SlotBase(1)) == sInstanceId)) {
        sSlot = 1;
        sPeerSlot = 0;
    } else {
        std::fclose(sChannelFile);
        sChannelFile = nullptr;
        return false;
    }
    WriteChannelSlot(0, 0, 0);
    port_log("netplay: channel open slot=%d id=%u\n", sSlot, sInstanceId);
    return true;
}

/* Reads the other slot. A slot counts as a live player once its heartbeat
 * moves, so leftovers from a crashed run are ignored. */
bool PollChannelPeer() {
    unsigned char buffer[kChannelBytes];
    const int base = SlotBase(sPeerSlot);

    if ((sChannelFile == nullptr) || (sPeerSlot < 0) || (ReadChannel(buffer) == false)) {
        return false;
    }
    const unsigned id = ReadU32(buffer + base + kSlotOffsetId);
    if ((id == 0) || (id == sInstanceId)) {
        return false;
    }
    if (sPaired && (id != sRemoteId)) {
        return false;
    }
    const unsigned heartbeat = ReadU32(buffer + base + kSlotOffsetHeartbeat);
    if (heartbeat != sPeerHeartbeat) {
        sPeerHeartbeat = heartbeat;
        sPeerHeartbeatChanges++;
        sPeerLastActivityFrame = sFrameCount;
        /* Two moving heartbeats prove the other instance is ticking in
         * Online mode right now, so a slot left by a closed window cannot
         * pair this one with a player who is not looking for a match. */
        if (sPeerHeartbeatChanges >= 2) {
            sPeerAlive = true;
            sRemoteId = id;
            sRemoteButtons = static_cast<unsigned short>(ReadU16(buffer + base + kSlotOffsetButtons));
            sRemoteStickX = static_cast<signed char>(buffer[base + kSlotOffsetStickX]);
            sRemoteStickY = static_cast<signed char>(buffer[base + kSlotOffsetStickY]);
            sRemoteFighter = static_cast<unsigned>(buffer[base + kSlotOffsetFighter]);
            sRemoteReady = (buffer[base + kSlotOffsetReady] != 0);
            sHasRemotePad = true;
            if (sIsHost == false) {
                const unsigned seed = ReadU32(buffer + base + kSlotOffsetSeed);
                if (seed != 0) {
                    sSharedSeed = static_cast<int>(seed);
                }
            }
        }
    }
    return sPeerAlive;
}

/* ── LAN discovery and pad relay ─────────────────────────────────────────── */

void CloseDiscovery() {
    CloseSocketHandle(sListenSocket);
    CloseSocketHandle(sAnnounceSocket);
    sListenSocket = kBadSocket;
    sAnnounceSocket = kBadSocket;
}

bool OpenDiscovery() {
    int reuse = 1;

    if (!EnsureNetStack()) {
        return false;
    }
    if ((sListenSocket != kBadSocket) && (sAnnounceSocket != kBadSocket)) {
        return true;
    }
    sListenSocket = socket(AF_INET, SOCK_DGRAM, 0);
    sAnnounceSocket = socket(AF_INET, SOCK_DGRAM, 0);
    if ((sListenSocket == kBadSocket) || (sAnnounceSocket == kBadSocket)) {
        CloseDiscovery();
        return false;
    }
    setsockopt(sListenSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
    setsockopt(sAnnounceSocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
    setsockopt(sAnnounceSocket, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
    if ((SetNonBlocking(sListenSocket) == false) || (SetNonBlocking(sAnnounceSocket) == false)) {
        CloseDiscovery();
        return false;
    }

    sockaddr_in listen_addr{};
    listen_addr.sin_family = AF_INET;
    listen_addr.sin_port = htons(kDiscoveryPort);
    listen_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sListenSocket, reinterpret_cast<sockaddr *>(&listen_addr), sizeof(listen_addr)) != 0) {
        CloseDiscovery();
        return false;
    }
    sockaddr_in announce_addr{};
    announce_addr.sin_family = AF_INET;
    announce_addr.sin_port = 0;
    announce_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sAnnounceSocket, reinterpret_cast<sockaddr *>(&announce_addr), sizeof(announce_addr)) != 0) {
        CloseDiscovery();
        return false;
    }
    ip_mreq group{};
    inet_pton(AF_INET, kDiscoveryGroup, &group.imr_multiaddr);
    group.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(sListenSocket, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char *>(&group), sizeof(group));
    int ttl = 1;
    int loop = 1;
    setsockopt(sAnnounceSocket, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char *>(&ttl), sizeof(ttl));
    setsockopt(sAnnounceSocket, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char *>(&loop), sizeof(loop));
    return true;
}

void SendProbe(Socket from, const sockaddr_in &target, bool is_reply) {
    unsigned char packet[kProbeBytes] = { 'S', 'S', '6', '4', 0, 0, 0, 0, 0, 0, 0, 0 };
    WriteU16(packet + 4, kProtocolVersion);
    WriteU32(packet + 6, sInstanceId);
    packet[10] = is_reply ? 1 : 0;
    sendto(from, reinterpret_cast<const char *>(packet), kProbeBytes, 0, reinterpret_cast<const sockaddr *>(&target),
           sizeof(target));
}

void SendProbes() {
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(kDiscoveryPort);
    inet_pton(AF_INET, kDiscoveryGroup, &target.sin_addr);
    SendProbe(sAnnounceSocket, target, false);
    target.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    SendProbe(sAnnounceSocket, target, false);
    target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SendProbe(sAnnounceSocket, target, false);
}

bool OpenRelay() {
    const unsigned short local_port = sIsHost ? kHostRelayPort : kClientRelayPort;
    int reuse = 1;

    if (!EnsureNetStack()) {
        return false;
    }
    sRelaySocket = socket(AF_INET, SOCK_DGRAM, 0);
    if (sRelaySocket == kBadSocket) {
        return false;
    }
    setsockopt(sRelaySocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
    if (SetNonBlocking(sRelaySocket) == false) {
        CloseSocketHandle(sRelaySocket);
        sRelaySocket = kBadSocket;
        return false;
    }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(local_port);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sRelaySocket, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0) {
        CloseSocketHandle(sRelaySocket);
        sRelaySocket = kBadSocket;
        return false;
    }
    sRelayTarget = sPeerAddress;
    sRelayTarget.sin_port = htons(sIsHost ? kClientRelayPort : kHostRelayPort);
    return true;
}

void SetPeerIdentity(unsigned id, const sockaddr_in &address, bool over_channel) {
    if (sPaired) {
        return;
    }
    sRemoteId = id;
    sPaired = true;
    sPairOverChannel = over_channel;
    sIsHost = (sInstanceId < sRemoteId);
    sPeerAddress = address;
    sRemoteReady = false;
    sPeerLastActivityFrame = sFrameCount;
    /* Same-machine pairing: the two windows share one input config, so host
     * reads device 0 (first pad) and client reads device 1 (second pad).
     * Each LAN machine has its own first pad on device 0. */
    syNetInputSetLocalPadDevice((over_channel && (sIsHost == false)) ? 1 : 0);
    if (sIsHost && (sSharedSeed == 0)) {
        sSharedSeed = static_cast<int>(MakeSeed());
        WriteChannelSlot(0, 0, 0);
    }
    if (over_channel == false) {
        CloseDiscovery();
        if (OpenRelay() == false) {
            port_log("netplay: relay socket failed\n");
        }
    }
    port_log("netplay: paired id=%u role=%s link=%s\n", sRemoteId, sIsHost ? "host" : "client",
             over_channel ? "same-machine" : "lan");
}

void PairOverChannel() {
    sockaddr_in loopback{};
    loopback.sin_family = AF_INET;
    loopback.sin_port = htons(kHostGamePort);
    loopback.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    SetPeerIdentity(sRemoteId, loopback, true);
}

void PairOverLan(const sockaddr_in &from, unsigned id) {
    if ((id == 0) || (id == sInstanceId)) {
        return;
    }
    SetPeerIdentity(id, from, false);
}

void DrainDiscovery() {
    unsigned char packet[kProbeBytes];
    sockaddr_in from{};
    int i;

    for (i = 0; i < 16; i++) {
        SockLen from_size = sizeof(from);
        int size = recvfrom(sListenSocket, reinterpret_cast<char *>(packet), sizeof(packet), 0,
                            reinterpret_cast<sockaddr *>(&from), &from_size);
        if (size != kProbeBytes) {
            break;
        }
        if (!HasMagic(packet)) {
            continue;
        }
        const unsigned id = ReadU32(packet + 6);
        if ((id == 0) || (id == sInstanceId)) {
            continue;
        }
        PairOverLan(from, id);
        if (!sPaired && (packet[10] == 0)) {
            SendProbe(sAnnounceSocket, from, true);
        }
    }
    for (i = 0; i < 16; i++) {
        SockLen from_size = sizeof(from);
        int size = recvfrom(sAnnounceSocket, reinterpret_cast<char *>(packet), sizeof(packet), 0,
                            reinterpret_cast<sockaddr *>(&from), &from_size);
        if (size != kProbeBytes) {
            break;
        }
        if (!HasMagic(packet)) {
            continue;
        }
        PairOverLan(from, ReadU32(packet + 6));
    }
}

void SendLanPad(unsigned short buttons, signed char stick_x, signed char stick_y) {
    unsigned char packet[kRelayBytes] = { 'S', 'S', '6', '4', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    WriteU16(packet + 4, kProtocolVersion);
    WriteU32(packet + 6, sInstanceId);
    WriteU16(packet + 10, buttons);
    packet[12] = static_cast<unsigned char>(stick_x);
    packet[13] = static_cast<unsigned char>(stick_y);
    WriteU32(packet + 14, static_cast<unsigned>(sSharedSeed));
    packet[18] = static_cast<unsigned char>(sLocalFighter & 0xFF);
    packet[kRelayOffsetReady] = sLocalReady ? 1 : 0;
    sendto(sRelaySocket, reinterpret_cast<const char *>(packet), kRelayBytes, 0,
           reinterpret_cast<const sockaddr *>(&sRelayTarget), sizeof(sRelayTarget));
}

void DrainLanPad() {
    unsigned char packet[64];
    sockaddr_in from{};
    int i;

    for (i = 0; i < 8; i++) {
        SockLen from_size = sizeof(from);
        int size = recvfrom(sRelaySocket, reinterpret_cast<char *>(packet), sizeof(packet), 0,
                            reinterpret_cast<sockaddr *>(&from), &from_size);
        if (size < kRelayBytes) {
            break;
        }
        if (!HasMagic(packet) || (ReadU32(packet + 6) != sRemoteId)) {
            continue;
        }
        sRemoteButtons = static_cast<unsigned short>(ReadU16(packet + 10));
        sRemoteStickX = static_cast<signed char>(packet[12]);
        sRemoteStickY = static_cast<signed char>(packet[13]);
        sRemoteFighter = static_cast<unsigned>(packet[18]);
        sRemoteReady = (packet[kRelayOffsetReady] != 0);
        sPeerLastActivityFrame = sFrameCount;
        sHasRemotePad = true;
        if (sIsHost == false) {
            const unsigned seed = ReadU32(packet + 14);
            if (seed != 0) {
                sSharedSeed = static_cast<int>(seed);
            }
        }
    }
}

/* ── pad apply ───────────────────────────────────────────────────────────── */

/* Online character select is solo: each machine shows the normal CSS with
 * only its own seat active, so this machine's pad always drives seat 0. The
 * peer's pad is never applied here — the two players are not in the same
 * room and must not move each other's cursor. */
void ApplyPads(unsigned short buttons, signed char stick_x, signed char stick_y) {
    syNetInputSetRelayPad(0, buttons, stick_x, stick_y);
}

void ClearPeerFields() {
    CloseSocketHandle(sRelaySocket);
    sRelaySocket = kBadSocket;
    sPaired = false;
    sPairOverChannel = false;
    sIsHost = false;
    sRemoteId = 0;
    sSharedSeed = 0;
    sLocalFighter = 0;
    sLocalReady = false;
    sRemoteFighter = 0;
    sRemoteReady = false;
    sHasRemotePad = false;
    sRemoteButtons = 0;
    sRemoteStickX = 0;
    sRemoteStickY = 0;
    sPeerHeartbeat = 0;
    sPeerHeartbeatChanges = 0;
    sPeerAlive = false;
    sPeerLastActivityFrame = sFrameCount;
}

/* Peer disappeared while Online: release its channel slot, drop the pair and
 * keep searching. The CSS sees the lost event, unreadies and shows the
 * "opponent lost / searching again" message. */
void HandlePeerLost() {
    const bool was_paired = sPaired;

    if ((sChannelFile != nullptr) && sPairOverChannel && (sPeerSlot >= 0)) {
        unsigned char id_zero[4] = { 0, 0, 0, 0 };
        if (std::fseek(sChannelFile, SlotBase(sPeerSlot), SEEK_SET) == 0) {
            std::fwrite(id_zero, 1, sizeof(id_zero), sChannelFile);
            std::fflush(sChannelFile);
        }
    }
    syNetPeerStopOnlineSession();
    CloseDiscovery();
    ClearPeerFields();
    syNetInputSetLocalPadDevice(0);
    if (sChannelFile != nullptr) {
        WriteChannelSlot(0, 0, 0);
    }
    if (was_paired) {
        sPeerLostEvent = true;
        port_log("netplay: opponent lost, searching again\n");
    }
}

/* Drop every matchmaking and transport handle so the next Online press starts
 * from a clean search. */
void ResetOnlineMatch() {
    if (sChannelFile != nullptr) {
        /* Release this instance's slot so the next Online search does not
         * bump into a dead id left in the channel file. */
        if (sSlot >= 0) {
            unsigned char id_zero[4] = { 0, 0, 0, 0 };
            if (std::fseek(sChannelFile, SlotBase(sSlot), SEEK_SET) == 0) {
                std::fwrite(id_zero, 1, sizeof(id_zero), sChannelFile);
                std::fflush(sChannelFile);
            }
        }
        std::fclose(sChannelFile);
        sChannelFile = nullptr;
    }
    CloseDiscovery();
    CloseSocketHandle(sRelaySocket);
    sRelaySocket = kBadSocket;
    ClearPeerFields();
    sSlot = -1;
    sPeerSlot = -1;
    sChannelTried = false;
    sPeerLostEvent = false;
    sReturnToOnlineAfterBattle = false;
}

} // namespace

/* ── public API ──────────────────────────────────────────────────────────── */

void Init() {
    sInstanceId = MakeInstanceId();
    port_log("netplay: online matchmaking armed instance=%u\n", sInstanceId);
}

void Tick() {
    unsigned short buttons = 0;
    signed char stick_x = 0;
    signed char stick_y = 0;

    /* Local VS and every other mode never pair or relay. */
    if (sOnlineMode == false) {
        return;
    }
    syNetInputGetLocalPad(&buttons, &stick_x, &stick_y);

    /* Battle: netinput owns the seats. Put this machine's pad in the device
     * slot of its own seat so the snapshot netinput reads is the local pad
     * (the client's seat is 1 even when its hardware pad is device 0). */
    if (syNetPeerIsOnlineSessionActive() != 0) {
        syNetInputSetRelayPad(sIsHost ? 0 : 1, buttons, stick_x, stick_y);
        return;
    }
    sFrameCount++;
    if (sChannelTried == false) {
        /* One attempt only: the file stays open for the whole session. */
        sChannelTried = true;
        OpenChannel();
    }

    if (sChannelFile != nullptr) {
        bool channel_peer_ok;

        WriteChannelSlot(buttons, stick_x, stick_y);
        channel_peer_ok = PollChannelPeer();
        if (channel_peer_ok && (sPaired == false)) {
            PairOverChannel();
        }
        if (sPaired && sPairOverChannel) {
            if ((channel_peer_ok == false) ||
                ((sFrameCount - sPeerLastActivityFrame) > kPeerTimeoutFrames)) {
                HandlePeerLost();
                return;
            }
            ApplyPads(buttons, stick_x, stick_y);
            return;
        }
    }

    if (sPaired == false) {
        if (OpenDiscovery() == false) {
            return;
        }
        if ((sFrameCount % kProbeIntervalFrames) == 1) {
            SendProbes();
        }
        DrainDiscovery();
        return;
    }
    if (sRelaySocket == kBadSocket) {
        HandlePeerLost();
        return;
    }
    SendLanPad(buttons, stick_x, stick_y);
    DrainLanPad();
    if ((sFrameCount - sPeerLastActivityFrame) > kPeerTimeoutFrames) {
        HandlePeerLost();
        return;
    }
    ApplyPads(buttons, stick_x, stick_y);
}

void PrepareBattle() {
    if ((sOnlineMode == false) || (sPaired == false)) {
        return;
    }
    const int local_player = sIsHost ? 0 : 1;
    const int remote_player = sIsHost ? 1 : 0;

    if (syNetPeerIsOnlineSessionActive() == 0) {
        char bind_address[32];
        char peer_address[32];
        char ip[32] = { 0 };

        std::snprintf(bind_address, sizeof(bind_address), "0.0.0.0:%u",
                      static_cast<unsigned>(sIsHost ? kHostGamePort : kClientGamePort));
        inet_ntop(AF_INET, const_cast<in_addr *>(&sPeerAddress.sin_addr), ip, sizeof(ip));
        std::snprintf(peer_address, sizeof(peer_address), "%s:%u", ip,
                      static_cast<unsigned>(sIsHost ? kClientGamePort : kHostGamePort));
        if (syNetPeerStartOnlineSession(local_player, remote_player, bind_address, peer_address,
                                        sIsHost ? 1 : 0, kInputDelayFrames) == 0) {
            port_log("netplay: online session start failed bind=%s peer=%s\n", bind_address, peer_address);
            return;
        }
    }
    /* Same seed on both machines: item spawns and every other random choice
     * then start from the same place. */
    syUtilsSetRandomSeed(sSharedSeed);
    port_log("netplay: battle armed role=%s local=%d remote=%d seed=%d\n", sIsHost ? "host" : "client",
             local_player, remote_player, sSharedSeed);
}

} // namespace ssb64::netplay

extern "C" void port_netplay_tick(void) {
    ssb64::netplay::Tick();
}

extern "C" void port_netplay_prepare_battle(void) {
    ssb64::netplay::PrepareBattle();
}

/* ── Online matchmaking surface used by the menus ────────────────────────── */

extern "C" void port_netplay_set_online_mode(int enabled) {
    using namespace ssb64::netplay;
    if (enabled != 0) {
        if (sOnlineMode == false) {
            ResetOnlineMatch();
            sOnlineMode = true;
            port_log("netplay: online mode on, searching\n");
        }
        return;
    }
    if (sOnlineMode != false) {
        port_log("netplay: online mode off\n");
    }
    sOnlineMode = false;
    syNetPeerStopOnlineSession();
    ResetOnlineMatch();
    syNetInputSetLocalPadDevice(0);
}

extern "C" int port_netplay_is_online_mode(void) {
    using namespace ssb64::netplay;
    return sOnlineMode ? 1 : 0;
}

extern "C" int port_netplay_online_is_paired(void) {
    using namespace ssb64::netplay;
    return sPaired ? 1 : 0;
}

extern "C" void port_netplay_set_online_fighter(int fighter_kind) {
    using namespace ssb64::netplay;
    if ((fighter_kind < 0) || (fighter_kind > 0xFF)) {
        return;
    }
    sLocalFighter = static_cast<unsigned>(fighter_kind) + 1U;
    sLocalReady = true;
    if (sChannelFile != nullptr) {
        WriteChannelSlot(0, 0, 0);
    }
}

extern "C" void port_netplay_online_clear_ready(void) {
    using namespace ssb64::netplay;
    sLocalFighter = 0;
    sLocalReady = false;
    if (sChannelFile != nullptr) {
        WriteChannelSlot(0, 0, 0);
    }
}

extern "C" int port_netplay_online_is_local_ready(void) {
    using namespace ssb64::netplay;
    return (sOnlineMode && sLocalReady) ? 1 : 0;
}

extern "C" int port_netplay_online_is_remote_ready(void) {
    using namespace ssb64::netplay;
    return (sOnlineMode && sPaired && sRemoteReady) ? 1 : 0;
}

extern "C" int port_netplay_online_consume_peer_lost(void) {
    using namespace ssb64::netplay;
    const int lost = sPeerLostEvent ? 1 : 0;
    sPeerLostEvent = false;
    return lost;
}

extern "C" void port_netplay_end_online_battle(void) {
    using namespace ssb64::netplay;
    const bool was_online = sOnlineMode;
    port_netplay_set_online_mode(0);
    if (was_online) {
        sReturnToOnlineAfterBattle = true;
    }
}

extern "C" int port_netplay_online_take_return(void) {
    using namespace ssb64::netplay;
    const int ret = sReturnToOnlineAfterBattle ? 1 : 0;
    sReturnToOnlineAfterBattle = false;
    return ret;
}

extern "C" int port_netplay_online_can_start(void) {
    using namespace ssb64::netplay;
    if ((sOnlineMode == false) || (sPaired == false) || (sSharedSeed == 0)) {
        return 0;
    }
    if ((sLocalReady == false) || (sRemoteReady == false)) {
        return 0;
    }
    if ((sLocalFighter == 0) || (sRemoteFighter == 0)) {
        return 0;
    }
    return 1;
}

extern "C" int port_netplay_online_get_remote_fighter(void) {
    using namespace ssb64::netplay;
    return (sRemoteFighter != 0) ? static_cast<int>(sRemoteFighter - 1U) : -1;
}

extern "C" int port_netplay_online_get_local_seat(void) {
    using namespace ssb64::netplay;
    return sIsHost ? 0 : 1;
}

extern "C" int port_netplay_online_get_stage(void) {
    using namespace ssb64::netplay;
    const unsigned seed = static_cast<unsigned>(sSharedSeed);
    return kStagePool[seed % static_cast<unsigned>(kStagePoolCount)];
}
