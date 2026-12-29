// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSocketOptions.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include "Interface/Core/OpcodeDispatcher.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <linux/limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <linux/if_alg.h>
#include <linux/sock_diag.h>
#include <linux/tcp.h>
#include <linux/bpf_common.h>
#include <linux/filter.h>
#include <memory>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>

#ifndef SO_RCVTIMEO_OLD
#define SO_RCVTIMEO_OLD 20
#endif
#ifndef SO_SNDTIMEO_OLD
#define SO_SNDTIMEO_OLD 21
#endif
#ifndef SO_RCVTIMEO_NEW
#define SO_RCVTIMEO_NEW 66
#endif
#ifndef SO_SNDTIMEO_NEW
#define SO_SNDTIMEO_NEW 67
#endif

namespace {
// This adapter intentionally supports a small set of flat option payloads.
// Nested guest pointers are decoded into host-owned objects before a host call.
static_assert(sizeof(int) == sizeof(int32_t));
static_assert(sizeof(socklen_t) == sizeof(uint32_t));
static_assert(IP_OPTIONS == 4);
static_assert(IP_MTU == 14);
static_assert(IPPROTO_UDP == 17);
static_assert(TCP_SYNCNT == 7);
static_assert(TCP_LINGER2 == 8);
static_assert(TCP_DEFER_ACCEPT == 9);
static_assert(TCP_WINDOW_CLAMP == 10);
static_assert(TCP_FASTOPEN == 23);
static_assert(TCP_SAVE_SYN == 27);
static_assert(TCP_SAVED_SYN == 28);
#ifdef TCP_RTO_MAX_MS
static_assert(TCP_RTO_MAX_MS == 44);
#endif
#ifdef TCP_RTO_MIN_US
static_assert(TCP_RTO_MIN_US == 45);
#endif
#ifdef TCP_DELACK_MAX_US
static_assert(TCP_DELACK_MAX_US == 46);
#endif

// The raw x86-64 timestamp option numbers are part of the guest ABI. The
// host's generic SO_TIMESTAMP macro may select either OLD or NEW at compile
// time, so keep both values explicit and pass them through unchanged.
enum : int {
  // New x86 Linux socket UAPI options may be newer than the SDK libc headers.
  GuestSOAttachBPF = 50,
  GuestSOSelectErrQueue = 45,
  GuestSOTxTime = 61,
  GuestTCPRtoMaxMS = 44,
  GuestTCPRtoMinUS = 45,
  GuestTCPDelackMaxUS = 46,
  GuestUDPCork = 1,
  GuestUDPSegment = 103,
  GuestUDPGRO = 104,
  GuestTCPInq = 36,
  GuestSOBufLock = 72,
  GuestSOTxRehash = 74,
  GuestSOInq = 84,
  GuestSOPeerName = 28,
  GuestSORcvPriority = 82,
  GuestSOPassPIDFD = 76,
  GuestSOPassRights = 83,
  GuestSOPeerPIDFD = 77,
  GuestSOPeerGroups = 59,
  GuestSOMemInfo = 55,
  GuestSOIncomingCPU = 49,
  GuestSOIncomingNAPIID = 56,
  GuestSOTimestampOld = 29,
  GuestSOTimestampNSOld = 35,
  GuestSOTimestampingOld = 37,
  GuestSOTimestampNew = 63,
  GuestSOTimestampNSNew = 64,
  GuestSOTimestampingNew = 65,
  GuestSOCookie = 57,
  GuestSOPeekOff = 42,
  GuestIPMSFilter = 41,
  GuestIPFreebind = 15,
  GuestIPBindAddressNoPort = 24,
  GuestIPRecvFragSize = 25,
  GuestIPRecvOrigDstAddr = 20,
  GuestIPUnicastIf = 50,
  GuestIPLocalPortRange = 51,
  GuestSONetNSCookie = 71,
  GuestIPv6MTU = 24,
  GuestIPv6RecvFragSize = 77,
  GuestIPv6RecvOrigDstAddr = 74,
  GuestIPv6ReceivePathMTU = 60,
  GuestIPv6PathMTU = 61,
  GuestIPv6DontFrag = 62,
  GuestIPv6TClass = 67,
  GuestIPv6AutoFlowLabel = 70,
  GuestIPv6MinHopCount = 73,
  GuestIPv6UnicastIf = 76,
  GuestIPv6Freebind = 78,
  // SO_BINDTOIFINDEX is a newer Linux UAPI option and may be absent from the
  // SDK headers used to build this adapter.
  GuestSOBindToIfIndex = 62,
};
#ifdef SO_ATTACH_BPF
static_assert(SO_ATTACH_BPF == GuestSOAttachBPF);
#endif
#ifdef SO_TXTIME
static_assert(SO_TXTIME == GuestSOTxTime);
#endif
#ifdef SO_INCOMING_CPU
static_assert(SO_INCOMING_CPU == GuestSOIncomingCPU);
#endif
#ifdef SO_INCOMING_NAPI_ID
static_assert(SO_INCOMING_NAPI_ID == GuestSOIncomingNAPIID);
#endif
#ifdef UDP_CORK
static_assert(UDP_CORK == GuestUDPCork);
#endif
#ifdef UDP_SEGMENT
static_assert(UDP_SEGMENT == GuestUDPSegment);
#endif
#ifdef UDP_GRO
static_assert(UDP_GRO == GuestUDPGRO);
#endif
#ifdef TCP_INQ
static_assert(TCP_INQ == GuestTCPInq);
#endif
#ifdef TCP_CM_INQ
static_assert(TCP_CM_INQ == GuestTCPInq);
#endif
#ifdef SO_BINDTOIFINDEX
static_assert(SO_BINDTOIFINDEX == GuestSOBindToIfIndex);
#endif
#ifdef SO_PEERNAME
static_assert(SO_PEERNAME == GuestSOPeerName);
#endif
#ifdef SO_INQ
static_assert(SO_INQ == GuestSOInq);
#endif
#ifdef SO_BUF_LOCK
static_assert(SO_BUF_LOCK == GuestSOBufLock);
#endif
#ifdef SO_TXREHASH
static_assert(SO_TXREHASH == GuestSOTxRehash);
#endif
#ifdef SO_RCVPRIORITY
static_assert(SO_RCVPRIORITY == GuestSORcvPriority);
#endif
#ifdef SO_SELECT_ERR_QUEUE
static_assert(SO_SELECT_ERR_QUEUE == GuestSOSelectErrQueue);
#endif
#ifdef SO_PASSRIGHTS
static_assert(SO_PASSRIGHTS == GuestSOPassRights);
#endif
#ifdef SO_RXQ_OVFL
static_assert(SO_RXQ_OVFL == 40);
#endif
#ifdef SO_PEEK_OFF
static_assert(SO_PEEK_OFF == GuestSOPeekOff);
#endif
#ifdef IPV6_MTU
static_assert(IPV6_MTU == GuestIPv6MTU);
#endif
#ifdef IP_FREEBIND
static_assert(IP_FREEBIND == GuestIPFreebind);
#endif
#ifdef IP_BIND_ADDRESS_NO_PORT
static_assert(IP_BIND_ADDRESS_NO_PORT == GuestIPBindAddressNoPort);
#endif
#ifdef IP_RECVFRAGSIZE
static_assert(IP_RECVFRAGSIZE == GuestIPRecvFragSize);
#endif
#ifdef IP_RECVORIGDSTADDR
static_assert(IP_RECVORIGDSTADDR == GuestIPRecvOrigDstAddr);
#endif
#ifdef IP_UNICAST_IF
static_assert(IP_UNICAST_IF == GuestIPUnicastIf);
#endif
#ifdef IP_LOCAL_PORT_RANGE
static_assert(IP_LOCAL_PORT_RANGE == GuestIPLocalPortRange);
#endif
#ifdef IPV6_FREEBIND
static_assert(IPV6_FREEBIND == GuestIPv6Freebind);
#endif
#ifdef IPV6_RECVFRAGSIZE
static_assert(IPV6_RECVFRAGSIZE == GuestIPv6RecvFragSize);
#endif
#ifdef IPV6_RECVORIGDSTADDR
static_assert(IPV6_RECVORIGDSTADDR == GuestIPv6RecvOrigDstAddr);
#endif
#ifdef IPV6_TCLASS
static_assert(IPV6_TCLASS == GuestIPv6TClass);
#endif
#ifdef IPV6_AUTOFLOWLABEL
static_assert(IPV6_AUTOFLOWLABEL == GuestIPv6AutoFlowLabel);
#endif
#ifdef IPV6_RECVPATHMTU
static_assert(IPV6_RECVPATHMTU == GuestIPv6ReceivePathMTU);
#endif
#ifdef IPV6_PATHMTU
static_assert(IPV6_PATHMTU == GuestIPv6PathMTU);
#endif
#ifdef IPV6_DONTFRAG
static_assert(IPV6_DONTFRAG == GuestIPv6DontFrag);
#endif
#ifdef IPV6_MINHOPCOUNT
static_assert(IPV6_MINHOPCOUNT == GuestIPv6MinHopCount);
#endif
#ifdef IPV6_UNICAST_IF
static_assert(IPV6_UNICAST_IF == GuestIPv6UnicastIf);
#endif

// x86-64 old time payloads and the NEW time64 payloads both use 64-bit
// seconds/subseconds. GuestMessage forwards ancillary bytes raw, so require
// the Wasm64 host layouts to match before enabling these options.
static_assert(sizeof(struct timeval) == 16);
static_assert(alignof(struct timeval) == 8);
static_assert(sizeof(struct timespec) == 16);
static_assert(alignof(struct timespec) == 8);
struct TimestampingWireValue {
  struct timespec Timestamps[3];
};
static_assert(sizeof(TimestampingWireValue) == 48);

struct GuestLinger {
  int32_t OnOff;
  int32_t Seconds;
};
static_assert(sizeof(GuestLinger) == 8);

struct GuestIPv6MTUInfo {
  struct sockaddr_in6 Address;
  uint32_t MTU;
};
static_assert(sizeof(struct sockaddr_in6) == 28);
static_assert(offsetof(struct sockaddr_in6, sin6_family) == 0);
static_assert(offsetof(struct sockaddr_in6, sin6_port) == 2);
static_assert(offsetof(struct sockaddr_in6, sin6_flowinfo) == 4);
static_assert(offsetof(struct sockaddr_in6, sin6_addr) == 8);
static_assert(offsetof(struct sockaddr_in6, sin6_scope_id) == 24);
static_assert(sizeof(GuestIPv6MTUInfo) == 32);
static_assert(offsetof(GuestIPv6MTUInfo, Address) == 0);
static_assert(offsetof(GuestIPv6MTUInfo, MTU) == 28);

// Linux SO_TIMESTAMPING uses this pair for both the x86-64 OLD and NEW
// option numbers. Its optlen==8 path copies both words; otherwise it reads
// only the first int and treats bind_phc as zero.
struct GuestSocketTimestamping {
  int32_t Flags;
  int32_t BindPHC;
};
static_assert(sizeof(GuestSocketTimestamping) == 8);
static_assert(offsetof(GuestSocketTimestamping, Flags) == 0);
static_assert(offsetof(GuestSocketTimestamping, BindPHC) == 4);

// x86-64 struct sock_txtime is an int clockid followed by u32 flags.
// Keep this owned wire value independent of libc's potentially older UAPI.
struct GuestSocketTxtime {
  int32_t ClockID;
  uint32_t Flags;
};
static_assert(sizeof(GuestSocketTxtime) == 8);
static_assert(offsetof(GuestSocketTxtime, ClockID) == 0);
static_assert(offsetof(GuestSocketTxtime, Flags) == 4);

// The x86-64 and *_NEW socket timeout ABI use two signed 64-bit fields.
struct KernelSocketTimeval {
  int64_t Seconds;
  int64_t Microseconds;
};
static_assert(sizeof(KernelSocketTimeval) == 16);

struct CompatSocketTimeval {
  int32_t Seconds;
  int32_t Microseconds;
};
static_assert(sizeof(CompatSocketTimeval) == 8);

struct GuestUCred {
  int32_t PID;
  uint32_t UID;
  uint32_t GID;
};
static_assert(sizeof(GuestUCred) == 12);
static_assert(offsetof(GuestUCred, PID) == 0);
static_assert(offsetof(GuestUCred, UID) == 4);
static_assert(offsetof(GuestUCred, GID) == 8);
static_assert(sizeof(struct ucred) == sizeof(GuestUCred));
static_assert(offsetof(struct ucred, pid) == offsetof(GuestUCred, PID));
static_assert(offsetof(struct ucred, uid) == offsetof(GuestUCred, UID));
static_assert(offsetof(struct ucred, gid) == offsetof(GuestUCred, GID));

// IP_MSFILTER has no native pointers or longs, so its x86-64 and i386 wire
// headers share the same fixed 16-byte prefix followed by 4-byte addresses.
struct GuestIPv4MSFilterHeader {
  struct in_addr MultiAddress;
  struct in_addr InterfaceAddress;
  uint32_t FilterMode;
  uint32_t NumSources;
};
static_assert(sizeof(GuestIPv4MSFilterHeader) == 16);
static_assert(offsetof(GuestIPv4MSFilterHeader, MultiAddress) == 0);
static_assert(offsetof(GuestIPv4MSFilterHeader, InterfaceAddress) == 4);
static_assert(offsetof(GuestIPv4MSFilterHeader, FilterMode) == 8);
static_assert(offsetof(GuestIPv4MSFilterHeader, NumSources) == 12);

// Pinned Linux include/net/tcp.h: TCP_CA_NAME_MAX.
constexpr std::size_t TCPCANameMax = 16;

// Pinned include/uapi/linux/tcp.h struct tcp_info wire size. The x86-64,
// i386, and Wasm64 layouts have the same offsets here: each u64 field starts
// at an 8-byte boundary even under the i386 ABI, and all three are little
// endian. Keep this cap independent of the SDK's possibly older tcp_info
// declaration so the host kernel can return the full pinned guest prefix.
constexpr std::size_t GuestTCPInfoSize = 280;
struct GuestTCPInfoWireLayout {
  uint8_t InitialBytes[8];
  uint32_t InitialCounters[24];
  uint64_t InitialRates[4];
  uint32_t SegmentCounters[6];
  uint64_t DeliveryCounters[4];
  uint32_t DeliveredCounters[2];
  uint64_t ByteCounters[2];
  uint32_t TailCounters[6];
  uint16_t TotalRTO;
  uint16_t TotalRTORecoveries;
  uint32_t FinalCounters[8];
  uint32_t ECNOptions;
};
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(GuestTCPInfoWireLayout) == GuestTCPInfoSize);
static_assert(offsetof(GuestTCPInfoWireLayout, InitialCounters) == 8);
static_assert(offsetof(GuestTCPInfoWireLayout, InitialRates) == 104);
static_assert(offsetof(GuestTCPInfoWireLayout, SegmentCounters) == 136);
static_assert(offsetof(GuestTCPInfoWireLayout, DeliveryCounters) == 160);
static_assert(offsetof(GuestTCPInfoWireLayout, ByteCounters) == 200);
static_assert(offsetof(GuestTCPInfoWireLayout, TotalRTO) == 240);
static_assert(offsetof(GuestTCPInfoWireLayout, FinalCounters) == 244);
static_assert(offsetof(GuestTCPInfoWireLayout, ECNOptions) == 276);

struct GuestSockFprog64 {
  uint16_t Length;
  uint8_t Padding[6];
  uint64_t Filter;
};
static_assert(sizeof(GuestSockFprog64) == 16);
static_assert(offsetof(GuestSockFprog64, Length) == 0);
static_assert(offsetof(GuestSockFprog64, Filter) == 8);

struct GuestSockFprog32 {
  uint16_t Length;
  uint8_t Padding[2];
  uint32_t Filter;
};
static_assert(sizeof(GuestSockFprog32) == 8);
static_assert(offsetof(GuestSockFprog32, Length) == 0);
static_assert(offsetof(GuestSockFprog32, Filter) == 4);

static_assert(sizeof(struct sock_filter) == 8);
static_assert(offsetof(struct sock_filter, code) == 0);
static_assert(offsetof(struct sock_filter, jt) == 2);
static_assert(offsetof(struct sock_filter, jf) == 3);
static_assert(offsetof(struct sock_filter, k) == 4);
static_assert(sizeof(struct sock_fprog) == 16);
static_assert(offsetof(struct sock_fprog, len) == 0);
static_assert(offsetof(struct sock_fprog, filter) == 8);
static_assert(sizeof(struct in_addr) == 4);
static_assert(sizeof(struct ip_mreq) == 8);
static_assert(sizeof(struct ip_mreqn) == 12);
static_assert(offsetof(struct ip_mreqn, imr_multiaddr) == 0);
static_assert(offsetof(struct ip_mreqn, imr_address) == sizeof(struct in_addr));
static_assert(offsetof(struct ip_mreqn, imr_ifindex) == 8);
static_assert(sizeof(struct ipv6_mreq) == 20);
static_assert(sizeof(gid_t) == sizeof(uint32_t));

// Linux's source-specific IPv4 options use the same 12-byte request for all
// four operations. The group API embeds an ABI-sized sockaddr_storage after
// a 32-bit interface index; x86-32's compat request has only 4-byte alignment.
struct GuestGroupRequest64 {
  uint32_t Interface;
  uint32_t Padding;
  uint8_t Group[128];
};
static_assert(sizeof(GuestGroupRequest64) == 136);
static_assert(offsetof(GuestGroupRequest64, Group) == 8);

struct GuestGroupRequest32 {
  uint32_t Interface;
  uint8_t Group[128];
};
static_assert(sizeof(GuestGroupRequest32) == 132);
static_assert(offsetof(GuestGroupRequest32, Group) == 4);

struct GuestGroupSourceRequest64 {
  uint32_t Interface;
  uint32_t Padding;
  uint8_t Group[128];
  uint8_t Source[128];
};
static_assert(sizeof(GuestGroupSourceRequest64) == 264);
static_assert(offsetof(GuestGroupSourceRequest64, Group) == 8);
static_assert(offsetof(GuestGroupSourceRequest64, Source) == 136);

struct GuestGroupSourceRequest32 {
  uint32_t Interface;
  uint8_t Group[128];
  uint8_t Source[128];
};
static_assert(sizeof(GuestGroupSourceRequest32) == 260);
static_assert(offsetof(GuestGroupSourceRequest32, Group) == 4);
static_assert(offsetof(GuestGroupSourceRequest32, Source) == 132);

// Linux group_filter uses sockaddr_storage for both the group and each source.
// The i386 compat form is packed with 4-byte alignment, moving the group and
// source list four bytes earlier than the native x86-64 form.
struct GuestGroupFilterHeader64 {
  uint32_t Interface;
  uint32_t Padding;
  uint8_t Group[128];
  uint32_t FilterMode;
  uint32_t NumSources;
};
static_assert(sizeof(GuestGroupFilterHeader64) == 144);
static_assert(offsetof(GuestGroupFilterHeader64, Group) == 8);
static_assert(offsetof(GuestGroupFilterHeader64, FilterMode) == 136);
static_assert(offsetof(GuestGroupFilterHeader64, NumSources) == 140);

struct GuestGroupFilterHeader32 {
  uint32_t Interface;
  uint8_t Group[128];
  uint32_t FilterMode;
  uint32_t NumSources;
} __attribute__((packed));
static_assert(sizeof(GuestGroupFilterHeader32) == 140);
static_assert(offsetof(GuestGroupFilterHeader32, Group) == 4);
static_assert(offsetof(GuestGroupFilterHeader32, FilterMode) == 132);
static_assert(offsetof(GuestGroupFilterHeader32, NumSources) == 136);

struct HostGroupFilterHeader {
  uint32_t Interface;
  struct sockaddr_storage Group;
  uint32_t FilterMode;
  uint32_t NumSources;
};
static_assert(sizeof(HostGroupFilterHeader) == 144);
static_assert(offsetof(HostGroupFilterHeader, Group) == 8);
static_assert(offsetof(HostGroupFilterHeader, FilterMode) == 136);
static_assert(offsetof(HostGroupFilterHeader, NumSources) == 140);

struct HostGroupRequest {
  uint32_t Interface;
  struct sockaddr_storage Group;
};
static_assert(sizeof(struct sockaddr_storage) == 128);
static_assert(alignof(struct sockaddr_storage) >= 8);
static_assert(sizeof(HostGroupRequest) == 136);
static_assert(offsetof(HostGroupRequest, Group) == 8);
struct HostGroupSourceRequest {
  uint32_t Interface;
  struct sockaddr_storage Group;
  struct sockaddr_storage Source;
};
static_assert(sizeof(HostGroupSourceRequest) == 264);
static_assert(offsetof(HostGroupSourceRequest, Group) == 8);
static_assert(offsetof(HostGroupSourceRequest, Source) == 136);
static_assert(sizeof(struct ip_mreq_source) == 12);
static_assert(offsetof(struct ip_mreq_source, imr_multiaddr) == 0);
static_assert(offsetof(struct ip_mreq_source, imr_interface) == 4);
static_assert(offsetof(struct ip_mreq_source, imr_sourceaddr) == 8);

// These option numbers are Linux UAPI values, even when libc feature macros
// hide the MCAST_* names from this translation unit.
enum : int {
  GuestMcastBlockSource = 43,
  GuestMcastUnblockSource = 44,
  GuestMcastJoinGroup = 42,
  GuestMcastLeaveGroup = 45,
  GuestMcastJoinSourceGroup = 46,
  GuestMcastLeaveSourceGroup = 47,
  GuestMcastMSFilter = 48,
};

// Linux's NGROUPS_MAX is the actual upper bound accepted by the kernel for a
// process's supplementary group list. Allocate this full bounded payload for
// the single host getsockopt call so the peer is sampled only once.
constexpr std::size_t PeerGroupsMaxBytes = static_cast<std::size_t>(NGROUPS_MAX) * sizeof(uint32_t);
static_assert(PeerGroupsMaxBytes <= UINT32_MAX);
constexpr std::size_t SocketMemInfoBytes = static_cast<std::size_t>(SK_MEMINFO_VARS) * sizeof(uint32_t);

enum class ValueKind : uint8_t {
  Unsupported,
  Integer,
  Timestamping,
  SocketTxtime,
  AlgorithmKey,
  AlgorithmAuthSize,
  PeerPIDFD,
  PeerGroups,
  SocketMemInfo,
  IPv4Scalar,
  IPv4Options,
  IPv6Scalar,
  IPv6PathMTU,
  SocketDeviceName,
  TCPInfo,
  TCPSavedSyn,
  IPv4MulticastIF,
  IPv4Membership,
  IPv4SourceMembership,
  IPv4MSFilter,
  IPv6Membership,
  GroupRequest,
  GroupSourceRequest,
  PeerCredentials,
  ClassicFilter,
  TCPString,
  Linger,
  OldTimeout,
  NewTimeout,
};

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

uint64_t ErrnoResult() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

bool IsGuest64Bit(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  return Frame->Thread != nullptr && Frame->Thread->OpDispatcher && Frame->Thread->OpDispatcher->GetGPROpSize() == FEXCore::IR::OpSize::i64Bit;
}

bool IsUDPIntegerOption(int32_t Level, int32_t Option) noexcept {
  return Level == IPPROTO_UDP &&
         (Option == GuestUDPCork || Option == GuestUDPSegment || Option == GuestUDPGRO);
}

bool IsSocketFilterOption(int32_t Level, int32_t Option) noexcept {
  if (Level != SOL_SOCKET) {
    return false;
  }
  if (Option == SO_ATTACH_FILTER) {
    return true;
  }
#ifdef SO_ATTACH_REUSEPORT_CBPF
  if (Option == SO_ATTACH_REUSEPORT_CBPF) {
    return true;
  }
#endif
  return false;
}

int ValidateSocketFD(int32_t FD, int* SocketTypeOut = nullptr) noexcept {
  if (FD < 0) {
    return EBADF;
  }
  int Type {};
  socklen_t Length = sizeof(Type);
  errno = 0;
  if (::getsockopt(FD, SOL_SOCKET, SO_TYPE, &Type, &Length) < 0) {
    const int Error = errno;
    return Error == 0 ? EIO : Error;
  }
  if (SocketTypeOut != nullptr) {
    *SocketTypeOut = Type;
  }
  return 0;
}

ValueKind GetSetValueKind(int32_t Level, int32_t Option) noexcept {
  if (Level == SOL_ALG) {
    switch (Option) {
    case ALG_SET_KEY: return ValueKind::AlgorithmKey;
    case ALG_SET_AEAD_AUTHSIZE: return ValueKind::AlgorithmAuthSize;
    default: return ValueKind::Unsupported;
    }
  }

  if (IsUDPIntegerOption(Level, Option)) {
    return ValueKind::Integer;
  }

  if (Level == SOL_SOCKET) {
    switch (Option) {
    case SO_DEBUG:
    case SO_REUSEADDR:
    case SO_DONTROUTE:
    case SO_BROADCAST:
    case SO_SNDBUF:
    case SO_RCVBUF:
#ifdef SO_SNDBUFFORCE
    case SO_SNDBUFFORCE:
#endif
#ifdef SO_RCVBUFFORCE
    case SO_RCVBUFFORCE:
#endif
    case SO_KEEPALIVE:
    case SO_OOBINLINE:
    case GuestSOSelectErrQueue:
    case GuestSOPeekOff:
#ifdef SO_NO_CHECK
    case SO_NO_CHECK:
#endif
    case SO_PRIORITY:
    case GuestSOBindToIfIndex:
    case GuestSOIncomingCPU:
#ifdef SO_REUSEPORT
    case SO_REUSEPORT:
#endif
#ifdef SO_PASSCRED
    case SO_PASSCRED:
#endif
    case GuestSOPassRights:
    case GuestSOPassPIDFD:
    case GuestSORcvPriority:
    case GuestSOInq:
    case GuestSOBufLock:
    case GuestSOTxRehash:
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
#ifdef SO_RXQ_OVFL
    case SO_RXQ_OVFL:
#else
    case 40: // SO_RXQ_OVFL
#endif
    case GuestSOTimestampOld:
    case GuestSOTimestampNSOld:
    case GuestSOTimestampNew:
    case GuestSOTimestampNSNew:
#ifdef SO_PASSSEC
    case SO_PASSSEC:
#endif
#ifdef SO_MARK
    case SO_MARK:
#endif
    case GuestSOAttachBPF:
    case SO_DETACH_FILTER:
      return ValueKind::Integer;
    case GuestSOTxTime: return ValueKind::SocketTxtime;
    case GuestSOTimestampingOld:
    case GuestSOTimestampingNew: return ValueKind::Timestamping;
#ifdef SO_BINDTODEVICE
    case SO_BINDTODEVICE: return ValueKind::SocketDeviceName;
#endif
    case SO_LINGER: return ValueKind::Linger;
    case SO_RCVTIMEO_OLD:
    case SO_SNDTIMEO_OLD: return ValueKind::OldTimeout;
    case SO_RCVTIMEO_NEW:
    case SO_SNDTIMEO_NEW: return ValueKind::NewTimeout;
    default: return ValueKind::Unsupported;
    }
  }

  if (Level == IPPROTO_TCP) {
    switch (Option) {
    case TCP_INFO: return ValueKind::TCPInfo;
    case TCP_CONGESTION: return ValueKind::TCPString;
    case TCP_NODELAY:
    case TCP_MAXSEG:
    case TCP_CORK:
    case TCP_KEEPIDLE:
    case TCP_KEEPINTVL:
    case TCP_KEEPCNT:
    case TCP_SYNCNT:
    case TCP_LINGER2:
    case TCP_DEFER_ACCEPT:
    case TCP_WINDOW_CLAMP:
    case TCP_USER_TIMEOUT:
    case TCP_FASTOPEN:
    case TCP_FASTOPEN_CONNECT:
    case TCP_NOTSENT_LOWAT:
    case TCP_QUICKACK:
    case GuestTCPInq:
    case GuestTCPRtoMaxMS:
    case GuestTCPRtoMinUS:
    case GuestTCPDelackMaxUS:
    case TCP_SAVE_SYN: return ValueKind::Integer;
    default: return ValueKind::Unsupported;
    }
  }

  if (Level == IPPROTO_IP) {
    switch (Option) {
    case IP_OPTIONS: return ValueKind::IPv4Options;
    case IP_TTL:
    case IP_TOS:
    case IP_PKTINFO:
    case IP_RECVTTL:
    case IP_RECVERR:
    case GuestIPFreebind:
    case GuestIPBindAddressNoPort:
    case GuestIPUnicastIf:
    case GuestIPLocalPortRange:
    case GuestIPRecvFragSize:
    case GuestIPRecvOrigDstAddr:
    case IP_MTU_DISCOVER:
    case IP_RECVTOS: return ValueKind::IPv4Scalar;
    case IP_MULTICAST_TTL:
    case IP_MULTICAST_LOOP: return ValueKind::IPv4Scalar;
    case IP_MULTICAST_IF: return ValueKind::IPv4MulticastIF;
    case IP_ADD_MEMBERSHIP:
    case IP_DROP_MEMBERSHIP: return ValueKind::IPv4Membership;
    case IP_ADD_SOURCE_MEMBERSHIP:
    case IP_DROP_SOURCE_MEMBERSHIP:
    case IP_BLOCK_SOURCE:
    case IP_UNBLOCK_SOURCE: return ValueKind::IPv4SourceMembership;
    case GuestMcastJoinGroup:
    case GuestMcastLeaveGroup: return ValueKind::GroupRequest;
    case GuestMcastBlockSource:
    case GuestMcastUnblockSource:
    case GuestMcastJoinSourceGroup:
    case GuestMcastLeaveSourceGroup: return ValueKind::GroupSourceRequest;
    case GuestIPMSFilter: return ValueKind::IPv4MSFilter;
    default: return ValueKind::Unsupported;
    }
  }

  if (Level == IPPROTO_IPV6) {
    switch (Option) {
    case IPV6_V6ONLY:
    case IPV6_RECVPKTINFO:
    case IPV6_UNICAST_HOPS:
    case IPV6_RECVHOPLIMIT:
    case IPV6_RECVERR:
    case GuestIPv6RecvFragSize:
    case GuestIPv6RecvOrigDstAddr:
    case GuestIPv6Freebind:
    case IPV6_MTU_DISCOVER:
    case IPV6_RECVTCLASS:
    case GuestIPv6TClass:
    case GuestIPv6AutoFlowLabel:
    case GuestIPv6DontFrag:
    case GuestIPv6MinHopCount:
    case GuestIPv6UnicastIf:
    case GuestIPv6MTU:
    case GuestIPv6ReceivePathMTU:
    case IPV6_MULTICAST_IF:
    case IPV6_MULTICAST_HOPS:
    case IPV6_MULTICAST_LOOP: return ValueKind::IPv6Scalar;
    case IPV6_JOIN_GROUP:
    case IPV6_LEAVE_GROUP: return ValueKind::IPv6Membership;
    case GuestMcastJoinGroup:
    case GuestMcastLeaveGroup: return ValueKind::GroupRequest;
    case GuestMcastBlockSource:
    case GuestMcastUnblockSource:
    case GuestMcastJoinSourceGroup:
    case GuestMcastLeaveSourceGroup: return ValueKind::GroupSourceRequest;
    default: return ValueKind::Unsupported;
    }
  }

  return ValueKind::Unsupported;
}

ValueKind GetGetValueKind(int32_t Level, int32_t Option) noexcept {
  if (IsUDPIntegerOption(Level, Option)) {
    return ValueKind::Integer;
  }

  if (Level == SOL_SOCKET) {
    switch (Option) {
    case GuestSOCookie:
    case GuestSONetNSCookie: return ValueKind::Integer;
    case SO_GET_FILTER: return ValueKind::ClassicFilter;
    case GuestSOMemInfo: return ValueKind::SocketMemInfo;
    case GuestSOPeerGroups: return ValueKind::PeerGroups;
    case GuestSOPeerPIDFD: return ValueKind::PeerPIDFD;
    case SO_TYPE:
    case SO_ERROR:
    case SO_ACCEPTCONN:
#ifdef SO_PROTOCOL
    case SO_PROTOCOL:
#endif
#ifdef SO_DOMAIN
    case SO_DOMAIN:
#endif
    case SO_RCVBUF:
    case SO_SNDBUF:
    case SO_DEBUG:
    case SO_REUSEADDR:
    case SO_DONTROUTE:
    case SO_BROADCAST:
    case SO_KEEPALIVE:
    case SO_OOBINLINE:
    case GuestSOSelectErrQueue:
    case GuestSOPeekOff:
#ifdef SO_NO_CHECK
    case SO_NO_CHECK:
#endif
    case SO_PRIORITY:
    case GuestSOBindToIfIndex:
    case GuestSOIncomingCPU:
    case GuestSOIncomingNAPIID:
#ifdef SO_REUSEPORT
    case SO_REUSEPORT:
#endif
#ifdef SO_PASSCRED
    case SO_PASSCRED:
#endif
    case GuestSOPassRights:
    case GuestSOPassPIDFD:
    case GuestSORcvPriority:
    case GuestSOBufLock:
    case GuestSOTxRehash:
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
#ifdef SO_RXQ_OVFL
    case SO_RXQ_OVFL:
#else
    case 40: // SO_RXQ_OVFL
#endif
    case GuestSOTimestampOld:
    case GuestSOTimestampNSOld:
    case GuestSOTimestampNew:
    case GuestSOTimestampNSNew:
#ifdef SO_PASSSEC
    case SO_PASSSEC:
#endif
#ifdef SO_MARK
    case SO_MARK:
#endif
      return ValueKind::Integer;
    case GuestSOTxTime: return ValueKind::SocketTxtime;
    case GuestSOTimestampingOld:
    case GuestSOTimestampingNew: return ValueKind::Timestamping;
#ifdef SO_BINDTODEVICE
    case SO_BINDTODEVICE: return ValueKind::SocketDeviceName;
#endif
#ifdef SO_PEERCRED
    case SO_PEERCRED: return ValueKind::PeerCredentials;
#endif
    case SO_LINGER: return ValueKind::Linger;
    case SO_RCVTIMEO_OLD:
    case SO_SNDTIMEO_OLD: return ValueKind::OldTimeout;
    case SO_RCVTIMEO_NEW:
    case SO_SNDTIMEO_NEW: return ValueKind::NewTimeout;
    default: return ValueKind::Unsupported;
    }
  }

  if (Level == IPPROTO_TCP) {
    switch (Option) {
    case TCP_CONGESTION: return ValueKind::TCPString;
    case TCP_INFO: return ValueKind::TCPInfo;
    case TCP_NODELAY:
    case TCP_MAXSEG:
    case TCP_CORK:
    case TCP_KEEPIDLE:
    case TCP_KEEPINTVL:
    case TCP_KEEPCNT:
    case TCP_SYNCNT:
    case TCP_LINGER2:
    case TCP_DEFER_ACCEPT:
    case TCP_WINDOW_CLAMP:
    case TCP_USER_TIMEOUT:
    case TCP_FASTOPEN:
    case TCP_FASTOPEN_CONNECT:
    case TCP_NOTSENT_LOWAT:
    case TCP_QUICKACK:
    case GuestTCPInq:
    case GuestTCPRtoMaxMS:
    case GuestTCPRtoMinUS:
    case GuestTCPDelackMaxUS:
    case TCP_SAVE_SYN: return ValueKind::Integer;
    case TCP_SAVED_SYN: return ValueKind::TCPSavedSyn;
    default: return ValueKind::Unsupported;
    }
  }

  if (Level == IPPROTO_IP) {
    switch (Option) {
    case IP_OPTIONS: return ValueKind::IPv4Options;
    case IP_TTL:
    case IP_TOS:
    case IP_PKTINFO:
    case IP_RECVTTL:
    case IP_RECVERR:
    case GuestIPFreebind:
    case GuestIPBindAddressNoPort:
    case GuestIPUnicastIf:
    case GuestIPLocalPortRange:
    case GuestIPRecvFragSize:
    case GuestIPRecvOrigDstAddr:
    case IP_MTU_DISCOVER:
    case IP_RECVTOS:
    case IP_MTU: return ValueKind::Integer;
    case IP_MULTICAST_TTL:
    case IP_MULTICAST_LOOP: return ValueKind::Integer;
    case IP_MULTICAST_IF: return ValueKind::IPv4MulticastIF;
    case GuestIPMSFilter: return ValueKind::IPv4MSFilter;
    default: return ValueKind::Unsupported;
    }
  }

  if (Level == IPPROTO_IPV6) {
    switch (Option) {
    case IPV6_V6ONLY:
    case IPV6_RECVPKTINFO:
    case IPV6_UNICAST_HOPS:
    case IPV6_RECVHOPLIMIT:
    case IPV6_RECVERR:
    case GuestIPv6Freebind:
    case GuestIPv6RecvFragSize:
    case GuestIPv6RecvOrigDstAddr:
    case IPV6_MTU_DISCOVER:
    case IPV6_RECVTCLASS:
    case GuestIPv6TClass:
    case GuestIPv6AutoFlowLabel:
    case GuestIPv6DontFrag:
    case GuestIPv6MinHopCount:
    case GuestIPv6UnicastIf:
    case GuestIPv6MTU:
    case GuestIPv6ReceivePathMTU: return ValueKind::Integer;
    case GuestIPv6PathMTU: return ValueKind::IPv6PathMTU;
    case IPV6_MULTICAST_IF:
    case IPV6_MULTICAST_HOPS:
    case IPV6_MULTICAST_LOOP: return ValueKind::Integer;
    default: return ValueKind::Unsupported;
    }
  }

  return ValueKind::Unsupported;
}

bool IsIPv4OrIPv6ScalarGet(int32_t Level, int32_t Option) noexcept {
  if (Level == IPPROTO_IP) {
    return Option == IP_RECVERR || Option == IP_MTU_DISCOVER || Option == IP_RECVTOS || Option == IP_MTU ||
           Option == GuestIPFreebind || Option == GuestIPBindAddressNoPort ||
           Option == GuestIPUnicastIf || Option == GuestIPLocalPortRange || Option == GuestIPRecvFragSize ||
           Option == GuestIPRecvOrigDstAddr;
  }
  if (Level == IPPROTO_IPV6) {
    return Option == IPV6_RECVERR || Option == IPV6_MTU_DISCOVER || Option == IPV6_RECVTCLASS ||
           Option == GuestIPv6MTU || Option == GuestIPv6ReceivePathMTU || Option == GuestIPv6Freebind ||
           Option == GuestIPv6TClass || Option == GuestIPv6AutoFlowLabel || Option == GuestIPv6DontFrag ||
           Option == GuestIPv6MinHopCount || Option == GuestIPv6UnicastIf || Option == GuestIPv6RecvFragSize ||
           Option == GuestIPv6RecvOrigDstAddr;
  }
  return false;
}

std::size_t ValueSize(ValueKind Kind, bool Guest64Bit) noexcept {
  switch (Kind) {
  case ValueKind::Integer: return sizeof(int32_t);
  case ValueKind::Timestamping: return sizeof(int32_t);
  case ValueKind::SocketTxtime: return sizeof(GuestSocketTxtime);
  case ValueKind::AlgorithmKey:
  case ValueKind::AlgorithmAuthSize: return 0;
  case ValueKind::PeerPIDFD: return sizeof(int32_t);
  case ValueKind::PeerGroups: return 0;
  case ValueKind::SocketMemInfo: return 0;
  case ValueKind::IPv4Scalar: return 0;
  case ValueKind::IPv4Options: return 0;
  case ValueKind::IPv6Scalar: return sizeof(int32_t);
  case ValueKind::IPv6PathMTU: return sizeof(GuestIPv6MTUInfo);
  case ValueKind::SocketDeviceName: return 0;
  case ValueKind::TCPInfo: return 0;
  case ValueKind::TCPSavedSyn: return 0;
  case ValueKind::IPv4MulticastIF: return sizeof(struct in_addr);
  case ValueKind::IPv4Membership: return sizeof(struct ip_mreq);
  case ValueKind::IPv4SourceMembership: return sizeof(struct ip_mreq_source);
  case ValueKind::IPv4MSFilter: return sizeof(GuestIPv4MSFilterHeader);
  case ValueKind::IPv6Membership: return sizeof(struct ipv6_mreq);
  case ValueKind::GroupRequest: return Guest64Bit ? sizeof(GuestGroupRequest64) : sizeof(GuestGroupRequest32);
  case ValueKind::GroupSourceRequest: return Guest64Bit ? sizeof(GuestGroupSourceRequest64) : sizeof(GuestGroupSourceRequest32);
  case ValueKind::PeerCredentials: return sizeof(GuestUCred);
  case ValueKind::TCPString: return 1;
  case ValueKind::Linger: return sizeof(GuestLinger);
  case ValueKind::OldTimeout: return Guest64Bit ? sizeof(KernelSocketTimeval) : sizeof(CompatSocketTimeval);
  case ValueKind::NewTimeout: return sizeof(KernelSocketTimeval);
  case ValueKind::ClassicFilter: return 0;
  case ValueKind::Unsupported: break;
  }
  return 0;
}

std::size_t MaxHostValueSize(ValueKind Kind) noexcept {
  switch (Kind) {
  case ValueKind::Integer: return sizeof(int32_t);
  case ValueKind::Timestamping: return sizeof(GuestSocketTimestamping);
  case ValueKind::SocketTxtime: return sizeof(GuestSocketTxtime);
  case ValueKind::AlgorithmKey:
  case ValueKind::AlgorithmAuthSize: return 0;
  case ValueKind::PeerPIDFD: return sizeof(int32_t);
  case ValueKind::PeerGroups: return PeerGroupsMaxBytes;
  case ValueKind::SocketMemInfo: return SocketMemInfoBytes;
  case ValueKind::IPv4Scalar:
  case ValueKind::IPv6Scalar: return sizeof(int32_t);
  case ValueKind::IPv6PathMTU: return sizeof(GuestIPv6MTUInfo);
  case ValueKind::IPv4Options: return 40;
  case ValueKind::SocketDeviceName: return IFNAMSIZ;
  case ValueKind::TCPInfo: return GuestTCPInfoSize;
  case ValueKind::TCPSavedSyn: return 0;
  case ValueKind::ClassicFilter: return static_cast<std::size_t>(BPF_MAXINSNS) * sizeof(struct sock_filter);
  case ValueKind::IPv4MulticastIF: return sizeof(struct in_addr);
  case ValueKind::IPv4Membership: return sizeof(struct ip_mreqn);
  case ValueKind::IPv4SourceMembership: return sizeof(struct ip_mreq_source);
  case ValueKind::IPv4MSFilter: return 0;
  case ValueKind::IPv6Membership: return sizeof(struct ipv6_mreq);
  case ValueKind::GroupRequest: return sizeof(HostGroupRequest);
  case ValueKind::GroupSourceRequest: return sizeof(HostGroupSourceRequest);
  case ValueKind::PeerCredentials: return sizeof(GuestUCred);
  case ValueKind::TCPString: return TCPCANameMax;
  case ValueKind::Linger: return sizeof(GuestLinger);
  case ValueKind::OldTimeout:
  case ValueKind::NewTimeout: return sizeof(KernelSocketTimeval);
  case ValueKind::Unsupported: break;
  }
  return 0;
}

bool CopyFromGuest(void* HostBuffer, uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX - Size) {
    return false;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(uint64_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX - Size) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), HostBuffer, Size) == 0;
}

constexpr std::size_t kStackSocketOptionBytes = 256;
using HostOptionBuffer = std::unique_ptr<void, decltype(&std::free)>;

void* AllocateOptionBuffer(std::size_t Size, void* StackBuffer, std::size_t StackCapacity, HostOptionBuffer& HeapBuffer) noexcept {
  if (Size == 0) {
    return nullptr;
  }
  if (Size <= StackCapacity) {
    return StackBuffer;
  }
  HeapBuffer.reset(std::malloc(Size));
  return HeapBuffer.get();
}

uint64_t GetTCPSavedSyn(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestOptval,
                        uint64_t GuestOptlenPointer, uint32_t GuestCapacity) {
  // TCP_SAVED_SYN is a consuming getter. First issue the kernel's short-buffer
  // query against owned storage; Linux reports the required size through
  // optlen and returns EINVAL without releasing the saved SYN. This lets us
  // validate guest output ranges before the one call that can consume it.
  uint8_t ProbeByte {};
  socklen_t RequiredLength {};
  errno = 0;
  if (::getsockopt(FD, IPPROTO_TCP, TCP_SAVED_SYN, &ProbeByte, &RequiredLength) == 0) {
    // No SYN has been retained. The kernel only writes optlen=0 in this case.
    if (!CopyToGuest(GuestOptlenPointer, &RequiredLength, sizeof(uint32_t))) {
      return ErrorResult(EFAULT);
    }
    return 0;
  }

  const int ProbeError = errno;
  if (ProbeError != EINVAL || RequiredLength == 0) {
    return ErrorResult(ProbeError != 0 ? ProbeError : EIO);
  }

  if (RequiredLength > static_cast<socklen_t>(INT32_MAX)) {
    return ErrorResult(EOVERFLOW);
  }

  // Linux updates optlen before checking/copying optval. Preserve that order
  // for short buffers and for a known-invalid output range, without consuming
  // the retained SYN.
  if (WafexValidateGuestRange(Frame, GuestOptlenPointer, sizeof(uint32_t),
                                FEXCore::CPU::WasmGuestAddressSpace::Write) != 0) {
    return ErrorResult(EFAULT);
  }

  const uint32_t GuestRequiredLength = static_cast<uint32_t>(RequiredLength);
  if (GuestCapacity < GuestRequiredLength) {
    if (!CopyToGuest(GuestOptlenPointer, &GuestRequiredLength, sizeof(GuestRequiredLength))) {
      return ErrorResult(EFAULT);
    }
    return ErrorResult(EINVAL);
  }

  if (WafexValidateGuestRange(Frame, GuestOptval, RequiredLength,
                                FEXCore::CPU::WasmGuestAddressSpace::Write) != 0) {
    if (!CopyToGuest(GuestOptlenPointer, &GuestRequiredLength, sizeof(GuestRequiredLength))) {
      return ErrorResult(EFAULT);
    }
    return ErrorResult(EFAULT);
  }

  alignas(8) uint8_t StackBuffer[kStackSocketOptionBytes];
  HostOptionBuffer HeapBuffer {nullptr, &std::free};
  uint8_t* HostBuffer = static_cast<uint8_t*>(AllocateOptionBuffer(RequiredLength, StackBuffer, sizeof(StackBuffer), HeapBuffer));
  if (HostBuffer == nullptr) {
    return ErrorResult(ENOMEM);
  }

  // The probe and final read are separate because getsockopt has no peek
  // operation. The accepted socket's saved SYN is stable in ordinary use; if
  // it changed, the kernel's short-buffer EINVAL still retains the new value.
  socklen_t HostLength = RequiredLength;
  errno = 0;
  if (::getsockopt(FD, IPPROTO_TCP, TCP_SAVED_SYN, HostBuffer, &HostLength) < 0) {
    const int HostError = errno;
    if (HostError == EINVAL && HostLength != 0) {
      const uint32_t UpdatedLength = static_cast<uint32_t>(HostLength);
      if (!CopyToGuest(GuestOptlenPointer, &UpdatedLength, sizeof(UpdatedLength))) {
        return ErrorResult(EFAULT);
      }
    }
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }

  if (HostLength > RequiredLength) {
    return ErrorResult(EOVERFLOW);
  }

  const uint32_t GuestOutputLength = static_cast<uint32_t>(HostLength);
  if (!CopyToGuest(GuestOptlenPointer, &GuestOutputLength, sizeof(GuestOutputLength))) {
    return ErrorResult(EFAULT);
  }
  if (!CopyToGuest(GuestOptval, HostBuffer, HostLength)) {
    // Preflight avoids consuming a SYN for an already-invalid range. A racing
    // unmap after the host call can still make this final copy fail after the
    // kernel has consumed the one-shot value.
    return ErrorResult(EFAULT);
  }
  return 0;
}

uint64_t SetSocketFilter(int32_t FD, int32_t Level, int32_t Option, uint64_t GuestOptval, int32_t Optlen, bool Guest64Bit) {
  const std::size_t GuestProgramSize = Guest64Bit ? sizeof(GuestSockFprog64) : sizeof(GuestSockFprog32);
  if (Optlen != static_cast<int32_t>(GuestProgramSize)) {
    return ErrorResult(EINVAL);
  }

  uint16_t ProgramLength {};
  uint64_t GuestFilter {};
  if (Guest64Bit) {
    GuestSockFprog64 Program {};
    if (!CopyFromGuest(&Program, GuestOptval, sizeof(Program))) {
      return ErrorResult(EFAULT);
    }
    ProgramLength = Program.Length;
    GuestFilter = Program.Filter;
  } else {
    GuestSockFprog32 Program {};
    if (!CopyFromGuest(&Program, GuestOptval, sizeof(Program))) {
      return ErrorResult(EFAULT);
    }
    ProgramLength = Program.Length;
    GuestFilter = Program.Filter;
  }

  // The Linux classic-BPF converter rejects both an empty program and a
  // program beyond BPF_MAXINSNS with EINVAL before semantic verification.
  if (ProgramLength == 0 || ProgramLength > BPF_MAXINSNS) {
    return ErrorResult(EINVAL);
  }

  const std::size_t FilterBytes = static_cast<std::size_t>(ProgramLength) * sizeof(struct sock_filter);
  alignas(struct sock_filter) std::byte StackFilter[kStackSocketOptionBytes];
  HostOptionBuffer HeapFilter {nullptr, &std::free};
  void* HostFilter = AllocateOptionBuffer(FilterBytes, StackFilter, sizeof(StackFilter), HeapFilter);
  if (HostFilter == nullptr) {
    return ErrorResult(ENOMEM);
  }
  if (!CopyFromGuest(HostFilter, GuestFilter, FilterBytes)) {
    return ErrorResult(EFAULT);
  }

  struct sock_fprog HostProgram {
    .len = ProgramLength, .filter = static_cast<struct sock_filter*>(HostFilter),
  };
  // Linux copy_bpf_fprog_from_user requires the native host struct size. The
  // guest's 32-bit header has already been expanded into this host-owned form.
  errno = 0;
  if (::setsockopt(FD, Level, Option, &HostProgram, sizeof(HostProgram)) < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  return 0;
}

uint64_t GetSocketFilter(int32_t FD, uint64_t GuestOptval, uint64_t GuestOptlenPointer, std::size_t GuestCapacity) {
  // SO_GET_FILTER measures the input optlen in instructions, then returns the
  // number of instructions there while copying that many * 8 bytes.
  const std::size_t HostCapacity = std::min<std::size_t>(GuestCapacity, BPF_MAXINSNS);
  alignas(struct sock_filter) std::byte StackFilter[kStackSocketOptionBytes];
  HostOptionBuffer HeapFilter {nullptr, &std::free};
  struct sock_filter* HostFilter = nullptr;
  if (HostCapacity != 0) {
    const std::size_t HostBytes = HostCapacity * sizeof(struct sock_filter);
    HostFilter = static_cast<struct sock_filter*>(AllocateOptionBuffer(HostBytes, StackFilter, sizeof(StackFilter), HeapFilter));
    if (HostFilter == nullptr) {
      return ErrorResult(ENOMEM);
    }
  }

  socklen_t HostFilterCount = static_cast<socklen_t>(HostCapacity);
  errno = 0;
  if (::getsockopt(FD, SOL_SOCKET, SO_GET_FILTER, HostFilter, &HostFilterCount) < 0) {
    return ErrnoResult();
  }
  if (HostFilterCount > BPF_MAXINSNS || (GuestCapacity != 0 && HostFilterCount > HostCapacity)) {
    return ErrorResult(EOVERFLOW);
  }

  // With input count zero the kernel only reports the attached program's
  // count, so it can exceed HostCapacity and optval must remain untouched.
  const std::size_t OutputBytes = GuestCapacity == 0 ? 0 : static_cast<std::size_t>(HostFilterCount) * sizeof(struct sock_filter);
  if (!CopyToGuest(GuestOptval, HostFilter, OutputBytes)) {
    return ErrorResult(EFAULT);
  }
  const uint32_t GuestFilterCount = HostFilterCount;
  if (!CopyToGuest(GuestOptlenPointer, &GuestFilterCount, sizeof(GuestFilterCount))) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

uint64_t GetSocketPeerGroups(int32_t FD, uint64_t GuestOptval, uint64_t GuestOptlenPointer, std::size_t GuestCapacity) {
  const std::size_t HostCapacity = std::min(GuestCapacity, PeerGroupsMaxBytes);
  alignas(gid_t) std::byte StackGroups[kStackSocketOptionBytes];
  HostOptionBuffer HeapGroups {nullptr, &std::free};
  void* HostGroups = AllocateOptionBuffer(HostCapacity, StackGroups, sizeof(StackGroups), HeapGroups);
  if (HostCapacity != 0 && HostGroups == nullptr) {
    return ErrorResult(ENOMEM);
  }

  // One host query preserves the peer credential snapshot and native short
  // buffer behavior. The maximum is the Linux NGROUPS_MAX bound; smaller guest
  // capacities are passed through so the kernel can report ERANGE in order.
  socklen_t HostLength = static_cast<socklen_t>(HostCapacity);
  errno = 0;
  if (::getsockopt(FD, SOL_SOCKET, GuestSOPeerGroups, HostGroups, &HostLength) < 0) {
    const int HostError = errno;
    if (HostError == ERANGE) {
      const uint32_t RequiredLength = HostLength;
      if (!CopyToGuest(GuestOptlenPointer, &RequiredLength, sizeof(RequiredLength))) {
        return ErrorResult(EFAULT);
      }
    }
    return ErrorResult(HostError != 0 ? HostError : EIO);
  }
  if (HostLength > HostCapacity || HostLength % sizeof(gid_t) != 0) {
    return ErrorResult(EOVERFLOW);
  }

  const uint32_t GuestLength = HostLength;
  // On success Linux copies the group array before updating optlen.
  if (!CopyToGuest(GuestOptval, HostGroups, HostLength)) {
    return ErrorResult(EFAULT);
  }
  if (!CopyToGuest(GuestOptlenPointer, &GuestLength, sizeof(GuestLength))) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

uint64_t GetSocketCookie(int32_t FD, int32_t Option, uint64_t GuestOptval, uint64_t GuestOptlenPointer, uint32_t GuestCapacity) {
  uint64_t HostCookie {};
  socklen_t HostLength = GuestCapacity;

  // The kernel validates the option-specific exact/minimum length before it
  // writes either output. In particular SO_COOKIE requires at least 8 bytes,
  // while SO_NETNS_COOKIE requires exactly 8. Keep that validation in the
  // real handler and copy from an owned host value only after success.
  errno = 0;
  if (::getsockopt(FD, SOL_SOCKET, Option, &HostCookie, &HostLength) < 0) {
    return ErrnoResult();
  }
  if (HostLength != sizeof(HostCookie)) {
    return ErrorResult(EOVERFLOW);
  }

  const uint32_t GuestLength = HostLength;
  // sk_getsockopt copies optval first and optlen second.
  if (!CopyToGuest(GuestOptval, &HostCookie, HostLength)) {
    return ErrorResult(EFAULT);
  }
  if (!CopyToGuest(GuestOptlenPointer, &GuestLength, sizeof(GuestLength))) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

uint64_t SetIPv4MSFilter(int32_t FD, uint64_t GuestOptval, int32_t Optlen) {
  const auto* InvalidOptval = reinterpret_cast<const void*>(static_cast<uintptr_t>(UINTPTR_MAX));

  // The pinned IP_MSFILTER setter checks the fixed header size and
  // net.core.optmem_max before memdup_sockptr, and performs no filter update
  // until that full copy succeeds. A bad-pointer call therefore preserves
  // the kernel's early size/protocol errors without mutating socket state.
  errno = 0;
  if (::setsockopt(FD, IPPROTO_IP, GuestIPMSFilter, InvalidOptval, static_cast<socklen_t>(Optlen)) == 0) {
    return 0;
  }
  const int PreflightError = errno;
  if (PreflightError != EFAULT) {
    return ErrorResult(PreflightError != 0 ? PreflightError : EIO);
  }

  alignas(GuestIPv4MSFilterHeader) std::byte StackFilter[kStackSocketOptionBytes];
  HostOptionBuffer HeapFilter {nullptr, &std::free};
  void* HostFilter = AllocateOptionBuffer(static_cast<std::size_t>(Optlen), StackFilter, sizeof(StackFilter), HeapFilter);
  if (HostFilter == nullptr) {
    return ErrorResult(ENOMEM);
  }
  if (!CopyFromGuest(HostFilter, GuestOptval, static_cast<std::size_t>(Optlen))) {
    return ErrorResult(EFAULT);
  }

  errno = 0;
  if (::setsockopt(FD, IPPROTO_IP, GuestIPMSFilter, HostFilter, static_cast<socklen_t>(Optlen)) < 0) {
    return ErrnoResult();
  }
  return 0;
}

uint64_t GetIPv4MSFilter(int32_t FD, uint64_t GuestOptval, uint64_t GuestOptlenPointer, uint32_t GuestCapacity) {
  const auto* InvalidOptval = reinterpret_cast<const void*>(static_cast<uintptr_t>(UINTPTR_MAX));
  GuestIPv4MSFilterHeader Header {};

  if (GuestCapacity < sizeof(Header)) {
    socklen_t HostLength = GuestCapacity;
    errno = 0;
    if (::getsockopt(FD, IPPROTO_IP, GuestIPMSFilter, &Header, &HostLength) < 0) {
      return ErrnoResult();
    }
    // The pinned handler rejects a short length before touching either output.
    return ErrorResult(EIO);
  }

  // Probe socket/protocol and the fixed input size before reading the guest
  // header. The handler only reads the pointer after these checks; this bad
  // pointer cannot reach ip_mc_msfget or change socket state.
  socklen_t ProbeLength = GuestCapacity;
  errno = 0;
  if (::getsockopt(FD, IPPROTO_IP, GuestIPMSFilter, const_cast<void*>(InvalidOptval), &ProbeLength) < 0) {
    const int ProbeError = errno;
    if (ProbeError != EFAULT) {
      return ErrorResult(ProbeError != 0 ? ProbeError : EIO);
    }
  } else {
    return ErrorResult(EIO);
  }

  if (!CopyFromGuest(&Header, GuestOptval, sizeof(Header))) {
    return ErrorResult(EFAULT);
  }
  const uint32_t RequestedSources = Header.NumSources;

  // Query the current source count with a zero-source request. Linux reports
  // the total in the header while returning only the fixed prefix.
  GuestIPv4MSFilterHeader QueryHeader = Header;
  QueryHeader.NumSources = 0;
  socklen_t QueryLength = sizeof(QueryHeader);
  errno = 0;
  if (::getsockopt(FD, IPPROTO_IP, GuestIPMSFilter, &QueryHeader, &QueryLength) < 0) {
    return ErrnoResult();
  }
  if (QueryLength != sizeof(QueryHeader)) {
    return ErrorResult(EOVERFLOW);
  }

  uint32_t Capacity = std::min(RequestedSources, QueryHeader.NumSources);
  alignas(GuestIPv4MSFilterHeader) std::byte StackFilter[kStackSocketOptionBytes];
  HostOptionBuffer HeapFilter {nullptr, &std::free};
  void* HostFilter = nullptr;
  std::size_t HostBufferSize {};
  socklen_t HostLength {};
  GuestIPv4MSFilterHeader* HostHeader {};

  for (;;) {
    constexpr std::size_t HeaderSize = sizeof(GuestIPv4MSFilterHeader);
    constexpr std::size_t SourceSize = sizeof(struct in_addr);
    std::size_t SourceBytes {};
    if (__builtin_mul_overflow(static_cast<std::size_t>(Capacity), SourceSize, &SourceBytes) ||
        __builtin_add_overflow(HeaderSize, SourceBytes, &HostBufferSize)) {
      return ErrorResult(EOVERFLOW);
    }
    HostFilter = AllocateOptionBuffer(HostBufferSize, StackFilter, sizeof(StackFilter), HeapFilter);
    if (HostFilter == nullptr) {
      return ErrorResult(ENOMEM);
    }

    HostHeader = static_cast<GuestIPv4MSFilterHeader*>(HostFilter);
    *HostHeader = Header;
    HostHeader->NumSources = Capacity;
    HostLength = GuestCapacity;
    errno = 0;
    if (::getsockopt(FD, IPPROTO_IP, GuestIPMSFilter, HostFilter, &HostLength) < 0) {
      return ErrnoResult();
    }
    if (HostLength < HeaderSize || HostLength > HostBufferSize || (HostLength - HeaderSize) % SourceSize != 0) {
      return ErrorResult(EOVERFLOW);
    }

    // If the filter grew since the size query, retry with the newly observed
    // prefix. Each retry grows Capacity, and each returned prefix comes from
    // one final kernel snapshot rather than combining separate snapshots.
    if (HostHeader->NumSources > Capacity && Capacity < RequestedSources) {
      const uint32_t NextCapacity = std::min(RequestedSources, HostHeader->NumSources);
      if (NextCapacity <= Capacity) {
        return ErrorResult(EOVERFLOW);
      }
      Capacity = NextCapacity;
      continue;
    }
    break;
  }

  const uint32_t GuestLength = HostLength;
  // ip_mc_msfget writes optlen first, then the fixed header, then the copied
  // source prefix. Keep those stores ordered so partial guest faults match.
  if (!CopyToGuest(GuestOptlenPointer, &GuestLength, sizeof(GuestLength))) {
    return ErrorResult(EFAULT);
  }
  if (!CopyToGuest(GuestOptval, HostFilter, sizeof(GuestIPv4MSFilterHeader))) {
    return ErrorResult(EFAULT);
  }
  const std::size_t SourceBytes = static_cast<std::size_t>(HostLength) - sizeof(GuestIPv4MSFilterHeader);
  if (SourceBytes != 0) {
    if (GuestOptval > UINT64_MAX - sizeof(GuestIPv4MSFilterHeader)) {
      return ErrorResult(EFAULT);
    }
    const auto* Sources = static_cast<const uint8_t*>(HostFilter) + sizeof(GuestIPv4MSFilterHeader);
    if (!CopyToGuest(GuestOptval + sizeof(GuestIPv4MSFilterHeader), Sources, SourceBytes)) {
      return ErrorResult(EFAULT);
    }
  }
  return 0;
}

uint64_t SetGroupFilter(int32_t FD, int32_t Level, uint64_t GuestOptval,
                        int32_t Optlen, bool Guest64Bit) {
  const auto *InvalidOptval =
      reinterpret_cast<const void *>(static_cast<uintptr_t>(UINTPTR_MAX));
  const bool CompatLengthOverflow = !Guest64Bit && Optlen > INT32_MAX - 4;
  const int32_t HostOptlen =
      Guest64Bit ? Optlen : (CompatLengthOverflow ? INT32_MAX : Optlen + 4);

  // The native and compat handlers both check the fixed header size and the
  // socket memory limit before copying optval. Translating the compat length
  // by four bytes makes the native checks match its packed 140-byte prefix.
  errno = 0;
  if (::setsockopt(FD, Level, GuestMcastMSFilter, InvalidOptval,
                   static_cast<socklen_t>(HostOptlen)) == 0) {
    return ErrorResult(EIO);
  }
  const int PreflightError = errno;
  if (PreflightError != EFAULT) {
    return ErrorResult(PreflightError != 0 ? PreflightError : EIO);
  }
  if (CompatLengthOverflow) {
    // The compat handler compares optlen against sysctl_optmem_max - 4. That
    // limit is an int and cannot exceed INT32_MAX, so an overflowing +4
    // translation is always over the compat memory limit.
    return ErrorResult(ENOBUFS);
  }

  const std::size_t HostBufferSize = static_cast<std::size_t>(HostOptlen);
  alignas(HostGroupFilterHeader) std::byte StackFilter[kStackSocketOptionBytes];
  HostOptionBuffer HeapFilter{nullptr, &std::free};
  void *HostFilter = AllocateOptionBuffer(HostBufferSize, StackFilter,
                                          sizeof(StackFilter), HeapFilter);
  if (HostFilter == nullptr) {
    return ErrorResult(ENOMEM);
  }

  if (Guest64Bit) {
    if (!CopyFromGuest(HostFilter, GuestOptval,
                       static_cast<std::size_t>(Optlen))) {
      return ErrorResult(EFAULT);
    }
  } else {
    auto *HostBytes = static_cast<uint8_t *>(HostFilter);
    if (!CopyFromGuest(HostBytes + sizeof(uint32_t), GuestOptval,
                       static_cast<std::size_t>(Optlen))) {
      return ErrorResult(EFAULT);
    }

    // The compat kernel places its packed group_filter at p + 4 so the
    // sockaddr_storage members are aligned. Move its interface index into the
    // native header slot; group/mode/count/source offsets then line up.
    std::memcpy(HostBytes, HostBytes + sizeof(uint32_t), sizeof(uint32_t));
    std::memset(HostBytes + sizeof(uint32_t), 0, sizeof(uint32_t));
  }

  const auto *HostHeader =
      static_cast<const HostGroupFilterHeader *>(HostFilter);
  if (!Guest64Bit && Level == IPPROTO_IP) {
    // compat_ip_set_mcast_msfilter checks the arithmetic overflow before the
    // variable-length check, then checks that length before igmp_max_msf.
    if (HostHeader->NumSources >= 0x1ffffffU) {
      return ErrorResult(ENOBUFS);
    }
    constexpr std::size_t GuestHeaderSize = sizeof(GuestGroupFilterHeader32);
    constexpr std::size_t SourceSize = sizeof(struct sockaddr_storage);
    const std::size_t RequiredLength =
        GuestHeaderSize +
        static_cast<std::size_t>(HostHeader->NumSources) * SourceSize;
    if (RequiredLength > static_cast<std::size_t>(Optlen)) {
      return ErrorResult(EINVAL);
    }
  }

  errno = 0;
  if (::setsockopt(FD, Level, GuestMcastMSFilter, HostFilter,
                   static_cast<socklen_t>(HostOptlen)) < 0) {
    return ErrnoResult();
  }
  return 0;
}

bool DecodeGroupFilterHeader(uint64_t GuestOptval, bool Guest64Bit,
                             HostGroupFilterHeader &HostHeader) noexcept {
  if (Guest64Bit) {
    return CopyFromGuest(&HostHeader, GuestOptval, sizeof(HostHeader));
  }

  GuestGroupFilterHeader32 GuestHeader{};
  if (!CopyFromGuest(&GuestHeader, GuestOptval, sizeof(GuestHeader))) {
    return false;
  }
  HostHeader = {};
  HostHeader.Interface = GuestHeader.Interface;
  std::memcpy(&HostHeader.Group, GuestHeader.Group, sizeof(GuestHeader.Group));
  HostHeader.FilterMode = GuestHeader.FilterMode;
  HostHeader.NumSources = GuestHeader.NumSources;
  return true;
}

uint64_t GetGroupFilter(int32_t FD, int32_t Level, uint64_t GuestOptval,
                        uint64_t GuestOptlenPointer, uint32_t GuestCapacity,
                        bool Guest64Bit) {
  const std::size_t GuestHeaderSize = Guest64Bit
                                          ? sizeof(GuestGroupFilterHeader64)
                                          : sizeof(GuestGroupFilterHeader32);
  const auto *InvalidOptval =
      reinterpret_cast<const void *>(static_cast<uintptr_t>(UINTPTR_MAX));

  // The handler checks the fixed header length before reading optval. Keep
  // socket/family dispatch and that length error ahead of the guest header
  // copy by probing with an unreadable host pointer.
  socklen_t ProbeLength =
      GuestCapacity < GuestHeaderSize
          ? static_cast<socklen_t>(
                Guest64Bit ? GuestCapacity : GuestCapacity + sizeof(uint32_t))
          : sizeof(HostGroupFilterHeader);
  errno = 0;
  if (::getsockopt(FD, Level, GuestMcastMSFilter,
                   const_cast<void *>(InvalidOptval), &ProbeLength) < 0) {
    const int ProbeError = errno;
    if (ProbeError != EFAULT) {
      return ErrorResult(ProbeError != 0 ? ProbeError : EIO);
    }
  } else {
    return ErrorResult(EIO);
  }

  HostGroupFilterHeader InitialHeader{};
  if (!DecodeGroupFilterHeader(GuestOptval, Guest64Bit, InitialHeader)) {
    return ErrorResult(EFAULT);
  }
  const uint32_t RequestedSources = InitialHeader.NumSources;

  // Query the total count with a zero-source request. The real handlers only
  // require the fixed header length and write no source entries for this call.
  HostGroupFilterHeader QueryHeader = InitialHeader;
  QueryHeader.NumSources = 0;
  socklen_t QueryLength = sizeof(QueryHeader);
  errno = 0;
  if (::getsockopt(FD, Level, GuestMcastMSFilter, &QueryHeader, &QueryLength) <
      0) {
    return ErrnoResult();
  }
  if (QueryLength != sizeof(QueryHeader)) {
    return ErrorResult(EOVERFLOW);
  }

  constexpr std::size_t SourceSize = sizeof(struct sockaddr_storage);
  uint32_t Capacity = std::min(RequestedSources, QueryHeader.NumSources);
  alignas(HostGroupFilterHeader) std::byte StackFilter[kStackSocketOptionBytes];
  HostOptionBuffer HeapFilter{nullptr, &std::free};
  void *HostFilter = nullptr;
  std::size_t HostBufferSize{};
  socklen_t HostLength{};
  HostGroupFilterHeader *HostHeader{};

  for (;;) {
    std::size_t SourceBytes{};
    if (__builtin_mul_overflow(static_cast<std::size_t>(Capacity), SourceSize, &SourceBytes) ||
        __builtin_add_overflow(sizeof(HostGroupFilterHeader), SourceBytes, &HostBufferSize)) {
      return ErrorResult(EOVERFLOW);
    }
    HostFilter = AllocateOptionBuffer(HostBufferSize, StackFilter,
                                      sizeof(StackFilter), HeapFilter);
    if (HostFilter == nullptr) {
      return ErrorResult(ENOMEM);
    }

    HostHeader = static_cast<HostGroupFilterHeader *>(HostFilter);
    *HostHeader = InitialHeader;
    HostHeader->NumSources = Capacity;
    HostLength = sizeof(HostGroupFilterHeader);
    errno = 0;
    if (::getsockopt(FD, Level, GuestMcastMSFilter, HostFilter,
                     &HostLength) < 0) {
      return ErrnoResult();
    }
    if (HostLength < sizeof(HostGroupFilterHeader) ||
        HostLength > HostBufferSize ||
        (HostLength - sizeof(HostGroupFilterHeader)) % SourceSize != 0) {
      return ErrorResult(EOVERFLOW);
    }

    // A concurrent membership update can increase the source count after the
    // query. Retry with a larger owned buffer before copying anything out.
    if (HostHeader->NumSources > Capacity && Capacity < RequestedSources) {
      const uint32_t NextCapacity =
          std::min(RequestedSources, HostHeader->NumSources);
      if (NextCapacity <= Capacity) {
        return ErrorResult(EOVERFLOW);
      }
      Capacity = NextCapacity;
      continue;
    }
    break;
  }

  const std::size_t ReturnedSources =
      (HostLength - sizeof(HostGroupFilterHeader)) / SourceSize;
  const uint64_t GuestSourcesOffset = GuestHeaderSize;
  for (std::size_t Index = 0; Index < ReturnedSources; ++Index) {
    const uint64_t GuestOffset = GuestSourcesOffset + Index * SourceSize;
    if (GuestOptval > UINT64_MAX - GuestOffset) {
      return ErrorResult(EFAULT);
    }
    const auto *HostSource = static_cast<const uint8_t *>(HostFilter) +
                             sizeof(HostGroupFilterHeader) + Index * SourceSize;
    if (!CopyToGuest(GuestOptval + GuestOffset, HostSource, SourceSize)) {
      return ErrorResult(EFAULT);
    }
  }

  if (!Guest64Bit && HostLength < sizeof(uint32_t)) {
    return ErrorResult(EOVERFLOW);
  }
  const uint32_t GuestLength =
      static_cast<uint32_t>(HostLength - (Guest64Bit ? 0 : sizeof(uint32_t)));
  if (!CopyToGuest(GuestOptlenPointer, &GuestLength, sizeof(GuestLength))) {
    return ErrorResult(EFAULT);
  }

  if (Guest64Bit) {
    if (!CopyToGuest(GuestOptval, HostFilter,
                     sizeof(HostGroupFilterHeader))) {
      return ErrorResult(EFAULT);
    }
  } else {
    const uint64_t ModeOffset = offsetof(GuestGroupFilterHeader32, FilterMode);
    const uint64_t NumSourcesOffset =
        offsetof(GuestGroupFilterHeader32, NumSources);
    if (GuestOptval > UINT64_MAX - ModeOffset ||
        !CopyToGuest(GuestOptval + ModeOffset, &HostHeader->FilterMode,
                     sizeof(HostHeader->FilterMode))) {
      return ErrorResult(EFAULT);
    }
    if (GuestOptval > UINT64_MAX - NumSourcesOffset ||
        !CopyToGuest(GuestOptval + NumSourcesOffset, &HostHeader->NumSources,
                     sizeof(HostHeader->NumSources))) {
      return ErrorResult(EFAULT);
    }
  }
  return 0;
}

uint64_t SetSocketOption(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level, int32_t Option, uint64_t GuestOptval, uint32_t RawOptlen) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const auto ErrorWithSocketCheck = [&](int FallbackError) noexcept -> uint64_t {
    const int SocketError = ValidateSocketFD(FD);
    return ErrorResult(SocketError != 0 ? SocketError : FallbackError);
  };

  const bool IsGroupFilter = Option == GuestMcastMSFilter &&
                             (Level == IPPROTO_IP || Level == IPPROTO_IPV6);
  const ValueKind Kind = GetSetValueKind(Level, Option);
  const bool IsFilterOptionKind = IsSocketFilterOption(Level, Option);
  if (Kind == ValueKind::Unsupported && !IsFilterOptionKind && !IsGroupFilter) {
    return ErrorWithSocketCheck(EOPNOTSUPP);
  }

  const int32_t Optlen = std::bit_cast<int32_t>(RawOptlen);
  if (Optlen < 0) {
    return ErrorWithSocketCheck(EINVAL);
  }

  // SO_INQ accepts exactly one int. Check the length before reading guest memory.
  if (Level == SOL_SOCKET && Option == GuestSOInq && Optlen != static_cast<int32_t>(sizeof(int32_t))) {
    return ErrorWithSocketCheck(EINVAL);
  }

  if (IsFilterOptionKind && (Frame->Thread == nullptr || !Frame->Thread->OpDispatcher)) {
    return ErrorWithSocketCheck(EFAULT);
  }
  const bool Guest64Bit = IsGuest64Bit(Frame);
  if (IsFilterOptionKind) {
    if (const int SocketError = ValidateSocketFD(FD); SocketError != 0) {
      return ErrorResult(SocketError);
    }
    return SetSocketFilter(FD, Level, Option, GuestOptval, Optlen, Guest64Bit);
  }
  if (Kind == ValueKind::IPv4MSFilter) {
    if (const int SocketError = ValidateSocketFD(FD); SocketError != 0) {
      return ErrorResult(SocketError);
    }
    return SetIPv4MSFilter(FD, GuestOptval, Optlen);
  }
  if (IsGroupFilter) {
    if (const int SocketError = ValidateSocketFD(FD); SocketError != 0) {
      return ErrorResult(SocketError);
    }
    return SetGroupFilter(FD, Level, GuestOptval, Optlen, Guest64Bit);
  }
  if (Kind == ValueKind::OldTimeout || Kind == ValueKind::NewTimeout) {
    if (Frame->Thread == nullptr || !Frame->Thread->OpDispatcher) {
      return ErrorWithSocketCheck(EFAULT);
    }
  }

  // IPv4 membership checks the socket protocol before optlen, unlike IPv6
  // membership. IPv6 scalar handlers also perform socket-type checks after
  // their optional four-byte input read. Preserve those kernel error/copy
  // orderings by leaving the final validation to setsockopt.
  const bool IPv4MembershipLengthOrder = Kind == ValueKind::IPv4Membership;
  const bool DeferIPv6Length = Level == IPPROTO_IPV6 &&
                             (Option == IPV6_MULTICAST_IF || Option == IPV6_MULTICAST_HOPS ||
                              Option == GuestIPv6AutoFlowLabel || Option == GuestIPv6DontFrag ||
                              Option == GuestIPv6UnicastIf || Option == GuestIPv6RecvFragSize ||
                              Option == GuestIPv6RecvOrigDstAddr);
  const bool DeferMembershipLengthOrder = Kind == ValueKind::IPv4SourceMembership || Kind == ValueKind::GroupRequest ||
                                         Kind == ValueKind::GroupSourceRequest;
  // sk_setsockopt checks SO_TXTIME's exact wire size before reading its value.
  if (Kind == ValueKind::SocketTxtime && Optlen != static_cast<int32_t>(sizeof(GuestSocketTxtime))) {
    return ErrorResult(EINVAL);
  }
  if (!IPv4MembershipLengthOrder && !DeferIPv6Length && !DeferMembershipLengthOrder &&
      Optlen < static_cast<int32_t>(ValueSize(Kind, Guest64Bit))) {
    return ErrorResult(EINVAL);
  }

  int HostOption = Option;
  int HostOptlen = Optlen;
  int32_t IntegerValue {};
  bool HostIntegerNull = false;
  GuestLinger LingerValue {};
  GuestSocketTimestamping TimestampingValue {};
  GuestSocketTxtime SocketTxtimeValue {};
  alignas(8) std::byte StackAlgorithmKey[kStackSocketOptionBytes];
  HostOptionBuffer HeapAlgorithmKey {nullptr, &std::free};
  void* AlgorithmKeyPtr = nullptr;
  bool AlgorithmKeyCopyFault = false;
  bool MembershipCopyFault = false;
  bool TCPInfoCopyFault = false;
  KernelSocketTimeval HostTimeval {};
  std::array<char, TCPCANameMax> TCPName {};
  std::array<char, IFNAMSIZ> DeviceName {};
  struct in_addr IPv4MulticastAddress {};
  std::array<uint8_t, 40> IPv4Options {};
  struct ip_mreq IPv4Membership {};
  struct ip_mreqn IPv4MembershipN {};
  struct ip_mreq_source IPv4SourceMembership {};
  struct ipv6_mreq IPv6Membership {};
  HostGroupRequest GroupRequest {};
  HostGroupSourceRequest GroupSourceRequest {};

  switch (Kind) {
  case ValueKind::TCPSavedSyn: return ErrorResult(EOPNOTSUPP);
  case ValueKind::Integer:
    if (!CopyFromGuest(&IntegerValue, GuestOptval, sizeof(IntegerValue))) {
      return ErrorResult(EFAULT);
    }
    break;
  case ValueKind::AlgorithmKey:
    if (Optlen != 0) {
      AlgorithmKeyPtr = AllocateOptionBuffer(static_cast<std::size_t>(Optlen), StackAlgorithmKey, sizeof(StackAlgorithmKey), HeapAlgorithmKey);
      if (AlgorithmKeyPtr == nullptr) {
        return ErrorResult(ENOMEM);
      }
      // Defer a guest read fault to the real AF_ALG setsockopt call. The
      // kernel checks the socket/type/state before it copies the key bytes.
      AlgorithmKeyCopyFault = !CopyFromGuest(AlgorithmKeyPtr, GuestOptval, static_cast<std::size_t>(Optlen));
    }
    break;
  case ValueKind::AlgorithmAuthSize:
    // AF_ALG encodes authsize in optlen and does not read optval.
    break;
  case ValueKind::Timestamping:
    if (Optlen == static_cast<int32_t>(sizeof(TimestampingValue))) {
      if (!CopyFromGuest(&TimestampingValue, GuestOptval, sizeof(TimestampingValue))) {
        return ErrorResult(EFAULT);
      }
    } else if (!CopyFromGuest(&TimestampingValue.Flags, GuestOptval, sizeof(TimestampingValue.Flags))) {
      return ErrorResult(EFAULT);
    }
    break;
  case ValueKind::SocketTxtime:
    if (!CopyFromGuest(&SocketTxtimeValue, GuestOptval, sizeof(SocketTxtimeValue))) {
      return ErrorResult(EFAULT);
    }
    break;
  case ValueKind::TCPString: {
    const std::size_t ReadLimit = std::min<std::size_t>(static_cast<std::size_t>(Optlen), TCPCANameMax - 1);
    for (std::size_t Index = 0; Index < ReadLimit; ++Index) {
      if (GuestOptval > UINT64_MAX - Index) {
        return ErrorResult(EFAULT);
      }
      uint8_t ByteValue {};
      if (!CopyFromGuest(&ByteValue, GuestOptval + Index, sizeof(ByteValue))) {
        return ErrorResult(EFAULT);
      }
      TCPName[Index] = static_cast<char>(ByteValue);
      if (ByteValue == 0) {
        break;
      }
    }
    // tcp.c reads at most TCP_CA_NAME_MAX - 1 bytes. Keep that bounded length
    // for the host call even if a guest NUL ended the copy earlier.
    HostOptlen = static_cast<int>(ReadLimit);
    break;
  }
  case ValueKind::IPv4Scalar: {
    // Linux reads the scalar before checking the exact length for these
    // options. Keep the original length and the unchanged wire bytes.
    const bool ExactLength = Option == GuestIPUnicastIf || Option == GuestIPLocalPortRange;
    if (Optlen >= static_cast<int32_t>(sizeof(IntegerValue))) {
      if (!CopyFromGuest(&IntegerValue, GuestOptval, sizeof(IntegerValue))) {
        return ErrorResult(EFAULT);
      }
      if (!ExactLength) {
        HostOptlen = sizeof(IntegerValue);
      }
    } else if (Optlen != 0) {
      uint8_t ByteValue {};
      if (!CopyFromGuest(&ByteValue, GuestOptval, sizeof(ByteValue))) {
        return ErrorResult(EFAULT);
      }
      IntegerValue = ByteValue;
      if (!ExactLength) {
        HostOptlen = sizeof(ByteValue);
      }
    } else {
      // These IPv4 options interpret a zero-length value as integer zero;
      // IP_TTL itself lets the kernel reject the missing byte.
      IntegerValue = 0;
      HostOptlen = 0;
    }
    break;
  }
  case ValueKind::IPv4Options:
    // Linux checks the 40-byte limit before copying the option bytes. The
    // socket has already been validated above; preserve that error ordering
    // and pass only an owned flat buffer to the host kernel parser.
    if (Optlen > static_cast<int32_t>(IPv4Options.size())) {
      return ErrorResult(EINVAL);
    }
    if (Optlen != 0 && !CopyFromGuest(IPv4Options.data(), GuestOptval, static_cast<std::size_t>(Optlen))) {
      return ErrorResult(EFAULT);
    }
    HostOptlen = Optlen;
    break;
  case ValueKind::SocketDeviceName: {
    // sock_setbindtodevice clamps the copy to IFNAMSIZ - 1 and zero-fills the
    // destination first. Copy the complete clamped prefix, including bytes
    // after an embedded NUL, because the kernel copy itself can fault there.
    const std::size_t CopySize = std::min<std::size_t>(static_cast<std::size_t>(Optlen), IFNAMSIZ - 1);
    if (!CopyFromGuest(DeviceName.data(), GuestOptval, CopySize)) {
      return ErrorResult(EFAULT);
    }
    HostOptlen = static_cast<int>(CopySize);
    break;
  }
  case ValueKind::IPv4MulticastIF: {
    int SocketType {};
    if (const int SocketError = ValidateSocketFD(FD, &SocketType); SocketError != 0) {
      return ErrorResult(SocketError);
    }
    if (SocketType == SOCK_STREAM) {
      // The IPv4 handler rejects stream sockets before validating the length
      // or copying the interface request.
      return ErrorResult(EINVAL);
    }
    if (Optlen >= static_cast<int32_t>(sizeof(struct ip_mreqn))) {
      if (!CopyFromGuest(&IPv4MembershipN, GuestOptval, sizeof(IPv4MembershipN))) {
        return ErrorResult(EFAULT);
      }
      HostOptlen = sizeof(IPv4MembershipN);
    } else if (Optlen >= static_cast<int32_t>(sizeof(struct ip_mreq))) {
      if (!CopyFromGuest(&IPv4Membership, GuestOptval, sizeof(IPv4Membership))) {
        return ErrorResult(EFAULT);
      }
      HostOptlen = sizeof(IPv4Membership);
    } else {
      // Linux interprets a 4..7 byte value as an in_addr for imr_address.
      if (!CopyFromGuest(&IPv4MulticastAddress, GuestOptval, sizeof(IPv4MulticastAddress))) {
        return ErrorResult(EFAULT);
      }
      HostOptlen = sizeof(IPv4MulticastAddress);
    }
    break;
  }
  case ValueKind::IPv4Membership: {
    int SocketType {};
    if (const int SocketError = ValidateSocketFD(FD, &SocketType); SocketError != 0) {
      return ErrorResult(SocketError);
    }
    if (SocketType == SOCK_STREAM) {
      // do_ip_setsockopt returns EPROTO for an Internet connection socket
      // before checking the length or reading the membership request.
      return ErrorResult(EPROTO);
    }
    if (Optlen < static_cast<int32_t>(sizeof(struct ip_mreq))) {
      return ErrorResult(EINVAL);
    }
    if (Optlen >= static_cast<int32_t>(sizeof(struct ip_mreqn))) {
      if (!CopyFromGuest(&IPv4MembershipN, GuestOptval, sizeof(IPv4MembershipN))) {
        return ErrorResult(EFAULT);
      }
      HostOptlen = sizeof(IPv4MembershipN);
    } else {
      if (!CopyFromGuest(&IPv4Membership, GuestOptval, sizeof(IPv4Membership))) {
        return ErrorResult(EFAULT);
      }
      HostOptlen = sizeof(IPv4Membership);
    }
    break;
  }
  case ValueKind::IPv4SourceMembership:
    // Source-specific IPv4 options require exactly ip_mreq_source before the
    // kernel attempts the user copy. Defer malformed lengths to the host
    // setsockopt so its level/protocol error precedence remains authoritative.
    if (Optlen != static_cast<int32_t>(sizeof(IPv4SourceMembership))) {
      MembershipCopyFault = true;
      break;
    }
    MembershipCopyFault = !CopyFromGuest(&IPv4SourceMembership, GuestOptval, sizeof(IPv4SourceMembership));
    HostOptlen = sizeof(IPv4SourceMembership);
    break;
  case ValueKind::IPv4MSFilter: return ErrorWithSocketCheck(EOPNOTSUPP);
  case ValueKind::IPv6Membership: {
    int SocketType {};
    if (const int SocketError = ValidateSocketFD(FD, &SocketType); SocketError != 0) {
      return ErrorResult(SocketError);
    }
    if (SocketType == SOCK_STREAM) {
      // IPv6 checks the minimum length first, then rejects connection sockets
      // before copying the request.
      return ErrorResult(EPROTO);
    }
    if (!CopyFromGuest(&IPv6Membership, GuestOptval, sizeof(IPv6Membership))) {
      return ErrorResult(EFAULT);
    }
    HostOptlen = sizeof(IPv6Membership);
    break;
  }
  case ValueKind::GroupRequest:
    if (Optlen < static_cast<int32_t>(ValueSize(Kind, Guest64Bit))) {
      // The family-specific kernel handler checks length before copying. Keep
      // that check after level/protocol dispatch by forwarding the short
      // length with an unreadable owned-pointer sentinel.
      MembershipCopyFault = true;
      break;
    }
    if (Guest64Bit) {
      GuestGroupRequest64 GuestRequest {};
      MembershipCopyFault = !CopyFromGuest(&GuestRequest, GuestOptval, sizeof(GuestRequest));
      if (!MembershipCopyFault) {
        GroupRequest.Interface = GuestRequest.Interface;
        std::memcpy(&GroupRequest.Group, GuestRequest.Group, sizeof(GuestRequest.Group));
      }
    } else {
      GuestGroupRequest32 GuestRequest {};
      MembershipCopyFault = !CopyFromGuest(&GuestRequest, GuestOptval, sizeof(GuestRequest));
      if (!MembershipCopyFault) {
        GroupRequest.Interface = GuestRequest.Interface;
        std::memcpy(&GroupRequest.Group, GuestRequest.Group, sizeof(GuestRequest.Group));
      }
    }
    // Translate the guest native/compat layout to the host layout. Keep
    // validation of family and the actual membership operation in the real
    // kernel setsockopt call.
    HostOptlen = sizeof(GroupRequest);
    break;
  case ValueKind::GroupSourceRequest:
    if (Optlen != static_cast<int32_t>(ValueSize(Kind, Guest64Bit))) {
      // The IPv4 and IPv6 RFC3678 handlers require an exact native/compat
      // request length before copying. Let the host perform that check after
      // level/protocol dispatch.
      MembershipCopyFault = true;
      HostOptlen = sizeof(GroupSourceRequest) - 1;
      break;
    }
    if (Guest64Bit) {
      GuestGroupSourceRequest64 GuestRequest {};
      MembershipCopyFault = !CopyFromGuest(&GuestRequest, GuestOptval, sizeof(GuestRequest));
      if (!MembershipCopyFault) {
        GroupSourceRequest.Interface = GuestRequest.Interface;
        std::memcpy(&GroupSourceRequest.Group, GuestRequest.Group, sizeof(GuestRequest.Group));
        std::memcpy(&GroupSourceRequest.Source, GuestRequest.Source, sizeof(GuestRequest.Source));
      }
    } else {
      GuestGroupSourceRequest32 GuestRequest {};
      MembershipCopyFault = !CopyFromGuest(&GuestRequest, GuestOptval, sizeof(GuestRequest));
      if (!MembershipCopyFault) {
        GroupSourceRequest.Interface = GuestRequest.Interface;
        std::memcpy(&GroupSourceRequest.Group, GuestRequest.Group, sizeof(GuestRequest.Group));
        std::memcpy(&GroupSourceRequest.Source, GuestRequest.Source, sizeof(GuestRequest.Source));
      }
    }
    // Both address families use the same host group_source_req layout.
    HostOptlen = sizeof(GroupSourceRequest);
    break;
  case ValueKind::IPv6Scalar:
    // Multicast IF/HOPS check socket type before optlen. AUTOFLOWLABEL and
    // DONTFRAG accept short inputs as zero without reading optval.
    // UNICAST_IF checks the exact length after reading a complete word and
    // interprets the unchanged bytes as a network-order interface index.
    HostOptlen = DeferIPv6Length ? Optlen : sizeof(IntegerValue);
    if (GuestOptval == 0) {
      IntegerValue = 0;
      HostIntegerNull = true;
    } else if (Optlen >= static_cast<int32_t>(sizeof(IntegerValue)) && !CopyFromGuest(&IntegerValue, GuestOptval, sizeof(IntegerValue))) {
      return ErrorResult(EFAULT);
    } else if (Optlen < static_cast<int32_t>(sizeof(IntegerValue))) {
      IntegerValue = 0;
    }
    break;
  case ValueKind::TCPInfo:
    // tcp_setsockopt checks the minimum int width, then copies one int before
    // returning ENOPROTOOPT for TCP_INFO. Defer short-length and guest-pointer
    // failures to the real kernel so protocol/length/copy error order remains
    // authoritative.
    if (Optlen < static_cast<int32_t>(sizeof(IntegerValue)) ||
        !CopyFromGuest(&IntegerValue, GuestOptval, sizeof(IntegerValue))) {
      TCPInfoCopyFault = true;
    }
    break;
  case ValueKind::Linger:
    if (!CopyFromGuest(&LingerValue, GuestOptval, sizeof(LingerValue))) {
      return ErrorResult(EFAULT);
    }
    break;
  case ValueKind::OldTimeout:
    if (Guest64Bit) {
      if (!CopyFromGuest(&HostTimeval, GuestOptval, sizeof(HostTimeval))) {
        return ErrorResult(EFAULT);
      }
    } else {
      CompatSocketTimeval GuestTimeval {};
      if (!CopyFromGuest(&GuestTimeval, GuestOptval, sizeof(GuestTimeval))) {
        return ErrorResult(EFAULT);
      }
      HostTimeval.Seconds = GuestTimeval.Seconds;
      HostTimeval.Microseconds = GuestTimeval.Microseconds;
      HostOption = Option == SO_RCVTIMEO_OLD ? SO_RCVTIMEO_NEW : SO_SNDTIMEO_NEW;
      HostOptlen = sizeof(HostTimeval);
    }
    break;
  case ValueKind::NewTimeout:
    if (!CopyFromGuest(&HostTimeval, GuestOptval, sizeof(HostTimeval))) {
      return ErrorResult(EFAULT);
    }
    break;
  case ValueKind::PeerCredentials: return ErrorResult(EOPNOTSUPP);
  case ValueKind::ClassicFilter:
  case ValueKind::PeerPIDFD:
  case ValueKind::PeerGroups:
  case ValueKind::SocketMemInfo:
  case ValueKind::IPv6PathMTU:
  case ValueKind::Unsupported: return ErrorResult(EOPNOTSUPP);
  }

  const void* Optval = nullptr;
  switch (Kind) {
  case ValueKind::Integer: Optval = &IntegerValue; break;
  case ValueKind::AlgorithmKey:
    Optval = AlgorithmKeyCopyFault ? reinterpret_cast<const void*>(static_cast<uintptr_t>(UINTPTR_MAX)) : AlgorithmKeyPtr;
    break;
  case ValueKind::AlgorithmAuthSize: Optval = nullptr; break;
  case ValueKind::Timestamping: Optval = &TimestampingValue; break;
  case ValueKind::SocketTxtime: Optval = &SocketTxtimeValue; break;
  case ValueKind::TCPString: Optval = TCPName.data(); break;
  case ValueKind::IPv4Scalar: Optval = &IntegerValue; break;
  case ValueKind::IPv4Options: Optval = IPv4Options.data(); break;
  case ValueKind::IPv6Scalar: Optval = HostIntegerNull ? nullptr : &IntegerValue; break;
  case ValueKind::IPv6PathMTU: return ErrorResult(EOPNOTSUPP);
  case ValueKind::SocketDeviceName: Optval = DeviceName.data(); break;
  case ValueKind::TCPInfo:
    Optval = TCPInfoCopyFault ? reinterpret_cast<const void*>(static_cast<uintptr_t>(UINTPTR_MAX)) : &IntegerValue;
    break;
  case ValueKind::IPv4MulticastIF:
    if (HostOptlen == sizeof(struct ip_mreqn)) {
      Optval = &IPv4MembershipN;
    } else if (HostOptlen == sizeof(struct ip_mreq)) {
      Optval = &IPv4Membership;
    } else {
      Optval = &IPv4MulticastAddress;
    }
    break;
  case ValueKind::IPv4Membership:
    Optval = HostOptlen == sizeof(struct ip_mreqn) ? static_cast<const void*>(&IPv4MembershipN) : static_cast<const void*>(&IPv4Membership);
    break;
  case ValueKind::IPv4SourceMembership:
    Optval = MembershipCopyFault ? reinterpret_cast<const void*>(static_cast<uintptr_t>(UINTPTR_MAX)) : &IPv4SourceMembership;
    break;
  case ValueKind::IPv4MSFilter: return ErrorResult(EOPNOTSUPP);
  case ValueKind::IPv6Membership: Optval = &IPv6Membership; break;
  case ValueKind::GroupRequest:
    Optval = MembershipCopyFault ? reinterpret_cast<const void*>(static_cast<uintptr_t>(UINTPTR_MAX)) : &GroupRequest;
    break;
  case ValueKind::GroupSourceRequest:
    Optval = MembershipCopyFault ? reinterpret_cast<const void*>(static_cast<uintptr_t>(UINTPTR_MAX)) : &GroupSourceRequest;
    break;
  case ValueKind::PeerCredentials: return ErrorResult(EOPNOTSUPP);
  case ValueKind::Linger: Optval = &LingerValue; break;
  case ValueKind::OldTimeout:
  case ValueKind::NewTimeout: Optval = &HostTimeval; break;
  case ValueKind::ClassicFilter:
  case ValueKind::PeerPIDFD:
  case ValueKind::PeerGroups:
  case ValueKind::SocketMemInfo:
  case ValueKind::TCPSavedSyn:
  case ValueKind::Unsupported: return ErrorResult(EOPNOTSUPP);
  }

  errno = 0;
  if (::setsockopt(FD, Level, HostOption, Optval, HostOptlen) < 0) {
    return ErrnoResult();
  }
  return 0;
}

uint64_t GetSocketOption(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level, int32_t Option, uint64_t GuestOptval,
                         uint64_t GuestOptlenPointer) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const auto ErrorWithSocketCheck = [&](int FallbackError) noexcept -> uint64_t {
    const int SocketError = ValidateSocketFD(FD);
    return ErrorResult(SocketError != 0 ? SocketError : FallbackError);
  };

  if (Level == SOL_SOCKET && Option == GuestSOPeerName) {
    uint32_t RawGuestLength {};
    if (!CopyFromGuest(&RawGuestLength, GuestOptlenPointer, sizeof(RawGuestLength))) {
      return ErrorWithSocketCheck(EFAULT);
    }
    const int32_t GuestLengthSigned = std::bit_cast<int32_t>(RawGuestLength);
    if (GuestLengthSigned < 0) {
      return ErrorWithSocketCheck(EINVAL);
    }

    struct sockaddr_storage Address {};
    socklen_t HostLength = static_cast<socklen_t>(RawGuestLength);
    errno = 0;
    if (::getsockopt(FD, SOL_SOCKET, GuestSOPeerName, &Address, &HostLength) < 0) {
      return ErrnoResult();
    }
    // SO_PEERNAME copies exactly the requested prefix before writing optlen.
    // Oversized requests are rejected by the host before touching Address.
    if (RawGuestLength > sizeof(Address)) {
      return ErrorResult(EOVERFLOW);
    }
    if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestOptval)), &Address,
                                 RawGuestLength) != 0) {
      return ErrorResult(EFAULT);
    }
    if (!CopyToGuest(GuestOptlenPointer, &RawGuestLength, sizeof(RawGuestLength))) {
      return ErrorResult(EFAULT);
    }
    return 0;
  }

  const bool IsGroupFilter = Option == GuestMcastMSFilter &&
                             (Level == IPPROTO_IP || Level == IPPROTO_IPV6);
  const ValueKind Kind = GetGetValueKind(Level, Option);
  if (Kind == ValueKind::Unsupported && !IsGroupFilter) {
    return ErrorWithSocketCheck(EOPNOTSUPP);
  }

  uint32_t RawGuestCapacity {};
  if (!CopyFromGuest(&RawGuestCapacity, GuestOptlenPointer, sizeof(RawGuestCapacity))) {
    return ErrorWithSocketCheck(EFAULT);
  }
  const int32_t GuestCapacitySigned = std::bit_cast<int32_t>(RawGuestCapacity);
  if (GuestCapacitySigned < 0) {
    return ErrorWithSocketCheck(EINVAL);
  }
  const std::size_t GuestCapacity = static_cast<std::size_t>(RawGuestCapacity);

  if (Kind == ValueKind::TCPSavedSyn) {
    return GetTCPSavedSyn(Frame, FD, GuestOptval, GuestOptlenPointer, RawGuestCapacity);
  }

  if (Level == SOL_SOCKET && (Option == GuestSOCookie || Option == GuestSONetNSCookie)) {
    return GetSocketCookie(FD, Option, GuestOptval, GuestOptlenPointer, RawGuestCapacity);
  }

  if (Kind == ValueKind::ClassicFilter) {
    return GetSocketFilter(FD, GuestOptval, GuestOptlenPointer, GuestCapacity);
  }
  if (Kind == ValueKind::PeerGroups) {
    return GetSocketPeerGroups(FD, GuestOptval, GuestOptlenPointer, GuestCapacity);
  }
  if (Kind == ValueKind::IPv4MSFilter) {
    return GetIPv4MSFilter(FD, GuestOptval, GuestOptlenPointer,
                           static_cast<uint32_t>(GuestCapacity));
  }
  if (IsGroupFilter) {
    return GetGroupFilter(FD, Level, GuestOptval, GuestOptlenPointer,
                          static_cast<uint32_t>(GuestCapacity),
                          IsGuest64Bit(Frame));
  }

  const bool Guest64Bit = IsGuest64Bit(Frame);
  if ((Kind == ValueKind::OldTimeout || Kind == ValueKind::NewTimeout) && (Frame->Thread == nullptr || !Frame->Thread->OpDispatcher)) {
    return ErrorResult(EFAULT);
  }

  int HostOption = Option;
  socklen_t HostOptlen = static_cast<socklen_t>(std::min(GuestCapacity, MaxHostValueSize(Kind)));
  if (Kind == ValueKind::OldTimeout && !Guest64Bit) {
    HostOption = Option == SO_RCVTIMEO_OLD ? SO_RCVTIMEO_NEW : SO_SNDTIMEO_NEW;
    HostOptlen = sizeof(KernelSocketTimeval);
  }
  if (Kind == ValueKind::PeerPIDFD) {
    // The host must return the complete fd even when the guest requested a
    // shorter prefix, so a later guest copy fault can roll the fd back.
    HostOptlen = sizeof(int32_t);
  }

  int32_t IntegerValue {};
  GuestSocketTimestamping TimestampingValue {};
  GuestSocketTxtime SocketTxtimeValue {};
  GuestIPv6MTUInfo IPv6MTUInfo {};
  GuestLinger LingerValue {};
  KernelSocketTimeval HostTimeval {};
  std::array<char, TCPCANameMax> TCPName {};
  std::array<char, GuestTCPInfoSize> TCPInfo {};
  std::array<uint32_t, SK_MEMINFO_VARS> SocketMemoryInfo {};
  std::array<char, IFNAMSIZ> DeviceName {};
  struct in_addr IPv4MulticastAddress {};
  std::array<uint8_t, 40> IPv4Options {};
  struct ucred HostCredentials {};
  GuestUCred GuestCredentials {};
  void* HostOptval = nullptr;
  switch (Kind) {
  case ValueKind::Integer: HostOptval = &IntegerValue; break;
  case ValueKind::PeerPIDFD: HostOptval = &IntegerValue; break;
  case ValueKind::Timestamping: HostOptval = &TimestampingValue; break;
  case ValueKind::SocketTxtime: HostOptval = &SocketTxtimeValue; break;
  case ValueKind::TCPString: HostOptval = TCPName.data(); break;
  case ValueKind::SocketDeviceName: HostOptval = DeviceName.data(); break;
  case ValueKind::TCPInfo: HostOptval = TCPInfo.data(); break;
  case ValueKind::SocketMemInfo: HostOptval = SocketMemoryInfo.data(); break;
  case ValueKind::IPv4Scalar:
  case ValueKind::IPv6Scalar: HostOptval = &IntegerValue; break;
  case ValueKind::IPv4Options: HostOptval = IPv4Options.data(); break;
  case ValueKind::IPv6PathMTU: HostOptval = &IPv6MTUInfo; break;
  case ValueKind::IPv4MulticastIF: HostOptval = &IPv4MulticastAddress; break;
  case ValueKind::IPv4Membership:
  case ValueKind::IPv4SourceMembership:
  case ValueKind::GroupRequest:
  case ValueKind::GroupSourceRequest:
  case ValueKind::IPv6Membership: return ErrorResult(EOPNOTSUPP);
  case ValueKind::IPv4MSFilter: return ErrorResult(EOPNOTSUPP);
  case ValueKind::PeerCredentials: HostOptval = &HostCredentials; break;
  case ValueKind::Linger: HostOptval = &LingerValue; break;
  case ValueKind::OldTimeout:
  case ValueKind::NewTimeout: HostOptval = &HostTimeval; break;
  case ValueKind::ClassicFilter:
  case ValueKind::AlgorithmKey:
  case ValueKind::AlgorithmAuthSize:
  case ValueKind::PeerGroups:
  case ValueKind::TCPSavedSyn:
  case ValueKind::Unsupported: return ErrorResult(EOPNOTSUPP);
  }

  errno = 0;
  if (::getsockopt(FD, Level, HostOption, HostOptval, &HostOptlen) < 0) {
    return ErrnoResult();
  }
  if (HostOptlen > MaxHostValueSize(Kind)) {
    if (Kind == ValueKind::PeerPIDFD && IntegerValue >= 0) {
      (void)::close(IntegerValue);
    }
    return ErrorResult(EOVERFLOW);
  }

  const void* GuestOutput = nullptr;
  std::size_t GuestOutputSize = std::min<std::size_t>(HostOptlen, GuestCapacity);
  uint32_t GuestOutputLength = static_cast<uint32_t>(GuestOutputSize);
  CompatSocketTimeval CompatOutput {};
  switch (Kind) {
  case ValueKind::Integer: GuestOutput = &IntegerValue; break;
  case ValueKind::PeerPIDFD: GuestOutput = &IntegerValue; break;
  case ValueKind::Timestamping: GuestOutput = &TimestampingValue; break;
  case ValueKind::SocketTxtime: GuestOutput = &SocketTxtimeValue; break;
  case ValueKind::TCPString: GuestOutput = TCPName.data(); break;
  case ValueKind::SocketDeviceName: GuestOutput = DeviceName.data(); break;
  case ValueKind::TCPInfo: GuestOutput = TCPInfo.data(); break;
  case ValueKind::SocketMemInfo: GuestOutput = SocketMemoryInfo.data(); break;
  case ValueKind::IPv4Scalar:
  case ValueKind::IPv6Scalar: GuestOutput = &IntegerValue; break;
  case ValueKind::IPv4Options: GuestOutput = IPv4Options.data(); break;
  case ValueKind::IPv4MulticastIF: GuestOutput = &IPv4MulticastAddress; break;
  case ValueKind::IPv4Membership:
  case ValueKind::IPv4SourceMembership:
  case ValueKind::GroupRequest:
  case ValueKind::GroupSourceRequest:
  case ValueKind::IPv6Membership: return ErrorResult(EOPNOTSUPP);
  case ValueKind::IPv4MSFilter: return ErrorResult(EOPNOTSUPP);
  case ValueKind::PeerCredentials:
    GuestCredentials = {
      .PID = HostCredentials.pid,
      .UID = HostCredentials.uid,
      .GID = HostCredentials.gid,
    };
    GuestOutput = &GuestCredentials;
    break;
  case ValueKind::Linger: GuestOutput = &LingerValue; break;
  case ValueKind::OldTimeout:
    if (Guest64Bit) {
      GuestOutput = &HostTimeval;
    } else {
      CompatOutput.Seconds = static_cast<int32_t>(HostTimeval.Seconds);
      CompatOutput.Microseconds = static_cast<int32_t>(HostTimeval.Microseconds);
      GuestOutput = &CompatOutput;
      GuestOutputSize = std::min(GuestCapacity, sizeof(CompatOutput));
      GuestOutputLength = static_cast<uint32_t>(GuestOutputSize);
    }
    break;
  case ValueKind::NewTimeout: GuestOutput = &HostTimeval; break;
  case ValueKind::IPv6PathMTU: GuestOutput = &IPv6MTUInfo; break;
  case ValueKind::ClassicFilter:
  case ValueKind::AlgorithmKey:
  case ValueKind::AlgorithmAuthSize:
  case ValueKind::PeerGroups:
  case ValueKind::TCPSavedSyn:
  case ValueKind::Unsupported: return ErrorResult(EOPNOTSUPP);
  }

  // These kernel getters update optlen before copying the option value.
  // TCP_INFO, TCP_CONGESTION, IP_MULTICAST_IF, and the IPv4/IPv6 scalar
  // options handled above use that order.
  if (Kind == ValueKind::TCPString || Kind == ValueKind::TCPInfo || Kind == ValueKind::IPv4MulticastIF ||
      IsUDPIntegerOption(Level, Option) ||
      Kind == ValueKind::IPv4Options || Kind == ValueKind::IPv6PathMTU || IsIPv4OrIPv6ScalarGet(Level, Option)) {
    if (!CopyToGuest(GuestOptlenPointer, &GuestOutputLength, sizeof(GuestOutputLength))) {
      return ErrorResult(EFAULT);
    }
    if (!CopyToGuest(GuestOptval, GuestOutput, GuestOutputSize)) {
      return ErrorResult(EFAULT);
    }
    return 0;
  }

  // SO_BINDTODEVICE copies a non-empty name first, then updates optlen. An
  // unbound socket returns an empty name and len=0 without touching optval.
  if (!CopyToGuest(GuestOptval, GuestOutput, GuestOutputSize)) {
    if (Kind == ValueKind::PeerPIDFD && IntegerValue >= 0) {
      (void)::close(IntegerValue);
    }
    return ErrorResult(EFAULT);
  }
  if (!CopyToGuest(GuestOptlenPointer, &GuestOutputLength, sizeof(GuestOutputLength))) {
    if (Kind == ValueKind::PeerPIDFD && IntegerValue >= 0) {
      (void)::close(IntegerValue);
    }
    return ErrorResult(EFAULT);
  }
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSetSockOpt(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level,
                                                                  int32_t Option, uint64_t GuestOptval, uint32_t GuestOptlen) {
  return SetSocketOption(Frame, FD, Level, Option, GuestOptval, GuestOptlen);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestGetSockOpt(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, int32_t Level,
                                                                  int32_t Option, uint64_t GuestOptval, uint64_t GuestOptlenPointer) {
  return GetSocketOption(Frame, FD, Level, Option, GuestOptval, GuestOptlenPointer);
}
