/// \file socket.cpp
/// A handy Socket wrapper library.
/// Written by Jaron Vietor in 2010 for DDVTech

#if defined(_WIN32)
#include <windows.h>
#include <winsock2.h>
#define CMSGHDR wsacmsghdr
#define G_IPV6_PKTINFO IPV6_PKTINFO
#elif defined(__CYGWIN__)
#define CMSGHDR cmsghdr
#define G_IPV6_PKTINFO IPV6_PKTINFO
#else
#define CMSGHDR cmsghdr
#define G_IPV6_PKTINFO IPV6_RECVPKTINFO
#endif

#include "defines.h"
#include "socket.h"
#include "timing.h"

#include <arpa/inet.h>
#include <bitset>
#include <cstdlib>
#include <ifaddrs.h>
#include <map>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define BUFFER_BLOCKSIZE 4096 // set buffer blocksize to 4KiB

#ifdef __CYGWIN__
#define SOCKETSIZE 8092ul
#else
#define SOCKETSIZE 51200ul
#endif

bool WS_STARTED = false;

/// Local-scope only helper function that prints address families
static const char *addrFam(int f){
  switch (f){
  case AF_UNSPEC: return "Unspecified";
  case AF_INET: return "IPv4";
  case AF_INET6: return "IPv6";
  case PF_UNIX: return "Unix";
  default: return "???";
  }
}

/// Calls gai_strerror with the given argument, calling regular strerror on the global errno as needed
static const char *gai_strmagic(int errcode){
  if (errcode == EAI_SYSTEM){
    return strerror(errno);
  }else{
    return gai_strerror(errcode);
  }
}

/// Internally used call to make an file descriptor blocking or not.
static void setFDBlocking(int FD, bool blocking) {
  int flags = fcntl(FD, F_GETFL, 0);
  if (!blocking) {
    flags |= O_NONBLOCK;
  } else {
    flags &= ~O_NONBLOCK;
  }
  fcntl(FD, F_SETFL, flags);
}

/// Internally used call to make an file descriptor blocking or not.
static bool isFDBlocking(int FD) {
  int flags = fcntl(FD, F_GETFL, 0);
  return !(flags & O_NONBLOCK);
}

Socket::Address::Address() {}

Socket::Address::Address(const std::string & rhs) {
  addr.assign(rhs);
}

Socket::Address::Address(const Util::ResizeablePointer & rhs) {
  addr.assign(rhs, rhs.size());
}

Socket::Address::Address(const void *rhs, size_t len) {
  assign(rhs, len);
}

Socket::Address::Address(const HTTP::URL & url) {
  std::deque<Socket::Address> A = getAddrs(url.host, url.getPort(), AF_UNSPEC, false);
  if (!A.size()) {
    WARN_MSG("Could not resolve address for %s:%" PRIu16, url.host.c_str(), url.getPort());
    return;
  }
  assign(A.begin()->addr, A.begin()->addr.size());
  if (A.size() > 1) {
    WARN_MSG("Multiple addresses found for %s:%" PRIu16 "; only using %s", url.host.c_str(), url.getPort(), toString().c_str());
  }
}

std::string Socket::Address::toString() const {
  if (!*this) { return "unset address"; }
  sa_family_t f = family();
  if (f == AF_INET) {
    const sockaddr_in *A = (const sockaddr_in *)(sockaddr *)(*this);
    return host() + ':' + std::to_string(ntohs(A->sin_port));
  }
  if (f == AF_INET6) {
    const sockaddr_in6 *A = (const sockaddr_in6 *)(sockaddr *)(*this);
    return "[" + host() + "]:" + std::to_string(ntohs(A->sin6_port));
  }
  return "unknown address type";
}

sa_family_t Socket::Address::family() const {
  if (!*this) { return AF_UNSPEC; }
  return ((sockaddr *)(*this))->sa_family;
}

bool Socket::Address::is4in6() const {
  if (!*this) { return false; }
  const sockaddr_in6 *A = (const sockaddr_in6 *)(sockaddr *)(*this);
  if (A->sin6_family != AF_INET6) { return false; }
  uint16_t *ip = (uint16_t *)&(A->sin6_addr);
  if (ip[0] || ip[1] || ip[2] || ip[3] || ip[4]) { return false; }
  return ip[5] == 0xffff;
}

/// True for 127.0.0.0/8, its IPv4-mapped form, and ::1.
bool Socket::Address::isLoopback() const {
  if (!*this) { return false; }
  if (family() == AF_INET) {
    const uint8_t *ip = ipPtr();
    return ip[0] == 127;
  }
  if (family() == AF_INET6) {
    const uint8_t *ip = ipPtr();
    if (is4in6()) { return ip[12] == 127; }
    return !memcmp(ip, "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\001", 16);
  }
  return false;
}

/// True for 0.0.0.0, its IPv4-mapped form, and ::.
bool Socket::Address::isWildcard() const {
  if (!*this) { return false; }
  if (family() == AF_INET) {
    const uint8_t *ip = ipPtr();
    return !ip[0] && !ip[1] && !ip[2] && !ip[3];
  }
  if (family() == AF_INET6) {
    const uint8_t *ip = ipPtr();
    if (is4in6()) { return !ip[12] && !ip[13] && !ip[14] && !ip[15]; }
    return !memcmp(ip, "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000", 16);
  }
  return false;
}

Socket::Address::operator bool() const {
  return addr.size();
}

const uint8_t *const Socket::Address::ipPtr() const {
  sa_family_t fam = family();
  if (fam == AF_INET) { return (const uint8_t *const)&(((const sockaddr_in *)(sockaddr *)(*this))->sin_addr); }
  if (fam == AF_INET6) { return (const uint8_t *const)&(((const sockaddr_in6 *)(sockaddr *)(*this))->sin6_addr); }
  return 0;
}

uint16_t Socket::Address::port() const {
  sa_family_t f = family();
  if (f == AF_INET) { return ntohs(((const sockaddr_in *)(sockaddr *)(*this))->sin_port); }
  if (f == AF_INET6) { return ntohs(((const sockaddr_in6 *)(sockaddr *)(*this))->sin6_port); }
  return 0;
}

void Socket::Address::setPort(uint16_t port) {
  sa_family_t f = family();
  if (f == AF_INET) { ((sockaddr_in *)(sockaddr *)(*this))->sin_port = htons(port); }
  if (f == AF_INET6) { ((sockaddr_in6 *)(sockaddr *)(*this))->sin6_port = htons(port); }
}

std::string Socket::Address::host() const {
  sa_family_t f = family();
  if (f == AF_INET) {
    // IPv4 - pretty easy, we simply convert to dotted-decimals notation
    const sockaddr_in *A = (const sockaddr_in *)(sockaddr *)(*this);
    uint8_t *ip = (uint8_t *)&(A->sin_addr);
    return std::to_string(ip[0]) + '.' + std::to_string(ip[1]) + '.' + std::to_string(ip[2]) + '.' + std::to_string(ip[3]);
  }
  if (f == AF_INET6) {
    // IPv6 is... tricky.
    // We split into 8 groups of 2 bytes in hex format separated by colons.
    // The first-longest runs of zeroes is replaced by just double colons.
    // If the first 5 groups are zero and group 6 is 0xffff, display the last 2 groups as an IPv4 address.
    const sockaddr_in6 *A = (const sockaddr_in6 *)(sockaddr *)(*this);
    uint8_t *ip = (uint8_t *)&(A->sin6_addr);
    uint16_t g[8];
    size_t runLen = 0;
    size_t runStart = 0;
    size_t curRunLen = 0;
    size_t curRunStart = 0;
    bool isIPv4 = true;
    for (size_t i = 0; i < 8; ++i) {
      g[i] = ((ip[2 * i] << 8) + ip[2 * i + 1]);
      if (i < 5 && g[i]) { isIPv4 = false; }
      if (i == 5 && g[i] != 0xffff) { isIPv4 = false; }
      if (!g[i]) {
        if (!curRunLen) { curRunStart = i; }
        ++curRunLen;
        if (curRunLen > runLen) {
          runLen = curRunLen;
          runStart = curRunStart;
        }
      } else {
        curRunLen = 0;
      }
    }
    std::stringstream r;
    if (isIPv4) {
      r << "::ffff:" << (int)ip[12] << '.' << (int)ip[13] << '.' << (int)ip[14] << '.' << (int)ip[15];
    } else {
      for (size_t i = 0; i < 8; ++i) {
        if (runLen > 1 && runStart == i) {
          r << ':';
          if (runLen > 7) { r << ':'; }
          i += runLen - 1;
          continue;
        }
        if (i) { r << ':'; }
        r << std::hex << g[i];
      }
    }
    return r.str();
  }
  return "";
}

void Socket::Address::swap(Address & rhs) {
  addr.swap(rhs.addr);
}

void Socket::Address::assign(const void *ptr, size_t len) {
  if (!len && ptr) {
    switch (((struct sockaddr *)ptr)->sa_family) {
      case AF_INET: len = sizeof(struct sockaddr_in); break;
      case AF_INET6: len = sizeof(struct sockaddr_in6); break;
      case PF_UNIX: len = sizeof(struct sockaddr_un); break;
      default: break;
    }
  }
  if (!len || !ptr) {
    FAIL_MSG("Cannot assign address from size-less pointer: address family not recognized");
    addr.truncate(0);
    return;
  }
  addr.assign(ptr, len);
}

bool Socket::Address::operator<(const Address & rhs) const {
  return addr < rhs.addr;
}

bool Socket::Address::operator==(const Address & rhs) const {
  return addr.size() && rhs.addr.size() && addr == rhs.addr;
}

Socket::Address & Socket::Address::operator=(const Socket::Address & rhs) {
  addr = rhs.addr;
  return *this;
}

Socket::Address & Socket::Address::operator=(const void *rhs) {
  assign(rhs);
  return *this;
}

void Socket::Address::reserve() {
  size_t max = sizeof(struct sockaddr_storage);
  if (!addr.allocate(max)) {
    FAIL_MSG("Out of memory allocating space for socket address!");
    return;
  }
  addr.truncate(0);
  addr.append(0, max);
}

void Socket::Address::clear() {
  addr.truncate(0);
}

std::string Socket::Address::binForm() const {
  char tmpBuffer[17] = "\000\000\000\000\000\000\000\000\000\000\377\377\000\000\000\000";
  switch (family()) {
    case AF_INET: memcpy(tmpBuffer + 12, ipPtr(), 4); break;
    case AF_INET6: memcpy(tmpBuffer, ipPtr(), 16); break;
    default: return ""; break;
  }
  return std::string(tmpBuffer, 16);
}

std::ostream & operator<<(std::ostream & o, const Socket::Address & a) {
  o << a.toString();
  return o;
}

bool Socket::isLocalhost(const std::string &remotehost){
  std::string tmpInput = remotehost;
  std::string bf = Socket::getBinForms(tmpInput);
  std::string tmpAddr;
  while (bf.size() >= 16){
    Socket::hostBytesToStr(bf.data(), 16, tmpAddr);
    if (isLocal(tmpAddr)){return true;}
    bf.erase(0, 17);
  }
  return false;
}

/// Checks if the given file descriptor is actually socket or not.
bool Socket::checkTrueSocket(int sock){
  struct stat sBuf;
  if (sock != -1 && !fstat(sock, &sBuf)){return S_ISSOCK(sBuf.st_mode);}
  return false;
}

void Socket::getLocal(std::deque<std::string> & addrs){
  struct ifaddrs *ifAddrStruct = NULL;
  struct ifaddrs *ifa = NULL;
  void *tmpAddrPtr = NULL;
  char addressBuffer[INET6_ADDRSTRLEN];
  getifaddrs(&ifAddrStruct);
  for (ifa = ifAddrStruct; ifa != NULL; ifa = ifa->ifa_next){
    if (!ifa->ifa_addr){continue;}
    if (ifa->ifa_addr->sa_family == AF_INET){// check it is IP4
      tmpAddrPtr = &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
      inet_ntop(AF_INET, tmpAddrPtr, addressBuffer, INET_ADDRSTRLEN);
      addrs.push_back(addressBuffer);
    }else if (ifa->ifa_addr->sa_family == AF_INET6){// check it is IP6
      tmpAddrPtr = &((struct sockaddr_in6 *)ifa->ifa_addr)->sin6_addr;
      inet_ntop(AF_INET6, tmpAddrPtr, addressBuffer, INET6_ADDRSTRLEN);
      addrs.push_back(addressBuffer);
    }
  }
  if (ifAddrStruct != NULL) freeifaddrs(ifAddrStruct);
}

bool Socket::isLocal(const std::string &remotehost){
  struct ifaddrs *ifAddrStruct = NULL;
  struct ifaddrs *ifa = NULL;
  void *tmpAddrPtr = NULL;
  bool ret = false;
  char addressBuffer[INET6_ADDRSTRLEN];

  getifaddrs(&ifAddrStruct);

  for (ifa = ifAddrStruct; ifa != NULL; ifa = ifa->ifa_next){
    if (!ifa->ifa_addr){continue;}
    if (ifa->ifa_addr->sa_family == AF_INET){// check it is IP4
      tmpAddrPtr = &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr;
      inet_ntop(AF_INET, tmpAddrPtr, addressBuffer, INET_ADDRSTRLEN);
      INSANE_MSG("Comparing '%s'  to '%s'", remotehost.c_str(), addressBuffer);
      if (remotehost == addressBuffer){
        ret = true;
        break;
      }
      INSANE_MSG("Comparing '%s'  to '::ffff:%s'", remotehost.c_str(), addressBuffer);
      if (remotehost == std::string("::ffff:") + addressBuffer){
        ret = true;
        break;
      }
    }else if (ifa->ifa_addr->sa_family == AF_INET6){// check it is IP6
      tmpAddrPtr = &((struct sockaddr_in6 *)ifa->ifa_addr)->sin6_addr;
      inet_ntop(AF_INET6, tmpAddrPtr, addressBuffer, INET6_ADDRSTRLEN);
      INSANE_MSG("Comparing '%s'  to '%s'", remotehost.c_str(), addressBuffer);
      if (remotehost == addressBuffer){
        ret = true;
        break;
      }
    }
  }
  if (ifAddrStruct != NULL) freeifaddrs(ifAddrStruct);
  return ret;
}

/// Helper function that matches two binary-format IPv6 addresses with prefix bits of prefix.
bool Socket::matchIPv6Addr(const std::string &A, const std::string &B, uint8_t prefix){
  if (!prefix){prefix = 128;}
  if (Util::printDebugLevel >= DLVL_MEDIUM){
    std::string Astr, Bstr;
    Socket::hostBytesToStr(A.data(), 16, Astr);
    Socket::hostBytesToStr(B.data(), 16, Bstr);
    MEDIUM_MSG("Matching: %s to %s with %u prefix", Astr.c_str(), Bstr.c_str(), prefix);
  }
  if (memcmp(A.data(), B.data(), prefix / 8)){return false;}
  if ((prefix % 8) && ((A.data()[prefix / 8] & (0xFF << (8 - (prefix % 8)))) !=
                       (B.data()[prefix / 8] & (0xFF << (8 - (prefix % 8)))))){
    return false;
  }
  return true;
}

/// Attempts to match the given address with optional subnet to the given binary-form IPv6 address.
/// Returns true if match could be made, false otherwise.
bool Socket::isBinAddress(const std::string & binAddr, std::string addr) {
  // Check if we need to do prefix matching
  uint8_t prefixLen = 0;
  if (addr.find('/') != std::string::npos) {
    prefixLen = atoi(addr.c_str() + addr.find('/') + 1);
    addr.erase(addr.find('/'), std::string::npos);
  }
  // Loops over all IPs for the given address and matches them in IPv6 form.
  std::deque<Socket::Address> addrs = getAddrs(addr, 0);
  for (const auto & A : addrs) {
    if (A.family() == AF_INET || A.is4in6()) {
      if (matchIPv6Addr(A.binForm(), binAddr, prefixLen ? prefixLen + 96 : 0)) { return true; }
    } else {
      if (matchIPv6Addr(A.binForm(), binAddr, prefixLen)) { return true; }
    }
  }
  return false;
}

/// Converts the given address with optional subnet to binary IPv6 form.
/// Returns 16 bytes of address, followed by 1 byte of subnet bits, zero or more times.
std::string Socket::getBinForms(std::string addr){
  // Check for empty address
  if (!addr.size()){return std::string(17, (char)0);}
  // Check if we need to do prefix matching
  uint8_t prefixLen = 128;
  if (addr.find('/') != std::string::npos){
    prefixLen = atoi(addr.c_str() + addr.find('/') + 1);
    addr.erase(addr.find('/'), std::string::npos);
  }
  // Loops over all IPs for the given address and converts to IPv6 binary form.
  struct addrinfo *result, *rp, hints;
  memset(&hints, 0, sizeof(struct addrinfo));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_ADDRCONFIG | AI_V4MAPPED | AI_ALL;
  hints.ai_protocol = 0;
  hints.ai_canonname = NULL;
  hints.ai_addr = NULL;
  hints.ai_next = NULL;
  int s = getaddrinfo(addr.c_str(), 0, &hints, &result);
  if (s != 0){return "";}
  std::string ret;
  for (rp = result; rp != NULL; rp = rp->ai_next){
    ret += Socket::Address(rp->ai_addr).binForm();
    if (rp->ai_family == AF_INET){
      ret += (char)(prefixLen <= 32 ? prefixLen + 96 : prefixLen);
    }else{
      ret += (char)prefixLen;
    }
  }
  freeaddrinfo(result);
  return ret;
}

std::deque<Socket::Address> Socket::getAddrs(std::string addr, uint16_t port, int family, bool v4MappedResults) {
  std::deque<Socket::Address> ret;
  struct addrinfo *result, *rp, hints;
  if (addr.substr(0, 7) == "::ffff:"){addr = addr.substr(7);}
  std::stringstream ss;
  ss << port;

  memset(&hints, 0, sizeof(struct addrinfo));
  // For unspecified, we do IPv6, then do IPv4 separately after
  hints.ai_family = family==AF_UNSPEC?AF_INET6:family;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_flags = AI_ADDRCONFIG | AI_PASSIVE;
  if (v4MappedResults) { hints.ai_flags |= AI_V4MAPPED | AI_ALL; }
  hints.ai_protocol = IPPROTO_UDP;
  int s = getaddrinfo(addr.c_str(), ss.str().c_str(), &hints, &result);
  if (!s){
    // Store each address in a string and put it in the deque.
    for (rp = result; rp != NULL; rp = rp->ai_next){
      ret.push_back(Socket::Address((char *)rp->ai_addr, rp->ai_addrlen));
    }
    freeaddrinfo(result);
  }

  // If failed or unspecified, (also) try IPv4
  if (s || family==AF_UNSPEC){
    hints.ai_family = AF_INET;
    s = getaddrinfo(addr.c_str(), ss.str().c_str(), &hints, &result);
    if (!s){
      // Store each address in a string and put it in the deque.
      for (rp = result; rp != NULL; rp = rp->ai_next){
        ret.push_back(Socket::Address((char *)rp->ai_addr, rp->ai_addrlen));
      }
      freeaddrinfo(result);
    }
  }

  // Return all we found
  return ret;
}

/// Checks bytes (length len) containing a binary-encoded IPv4 or IPv6 IP address, and writes it in
/// human-readable notation to target. Writes "unknown" if it cannot decode to a sensible value.
void Socket::hostBytesToStr(const char *bytes, size_t len, std::string &target){
  switch (len){
  case 4:
    char tmpstr[16];
    snprintf(tmpstr, 16, "%hhu.%hhu.%hhu.%hhu", bytes[0], bytes[1], bytes[2], bytes[3]);
    target = tmpstr;
    break;
  case 16:
    if (memcmp(bytes, "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000", 15) == 0){
      if (bytes[15] == 0){
        target = "::";
        return;
      }
      char tmpstr[6];
      snprintf(tmpstr, 6, "::%hhu", bytes[15]);
      target = tmpstr;
      return;
    }
    if (memcmp(bytes, "\000\000\000\000\000\000\000\000\000\000\377\377", 12) == 0){
      char tmpstr[16];
      snprintf(tmpstr, 16, "%hhu.%hhu.%hhu.%hhu", bytes[12], bytes[13], bytes[14], bytes[15]);
      target = tmpstr;
    }else{
      char tmpstr[40];
      snprintf(tmpstr, 40, "%.2x%.2x:%.2x%.2x:%.2x%.2x:%.2x%.2x:%.2x%.2x:%.2x%.2x:%.2x%.2x:%.2x%.2x",
               bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
               bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
      target = tmpstr;
    }
    break;
  default: target = "unknown"; break;
  }
}

/// Gets bound host and port for a socket and returns them by reference.
/// Returns true on success and false on failure.
Socket::Address Socket::getSocketName(int fd) {
  struct sockaddr_in6 tmpaddr;
  socklen_t len = sizeof(tmpaddr);
  if (getsockname(fd, (sockaddr *)&tmpaddr, &len)) { return Socket::Address(); }
  return Socket::Address(&tmpaddr, len);
}

/// Gets peer host and port for a socket and returns them by reference.
/// Returns true on success and false on failure.
Socket::Address Socket::getPeerName(int fd) {
  struct sockaddr_in6 tmpaddr;
  socklen_t len = sizeof(tmpaddr);
  if (getpeername(fd, (sockaddr *)&tmpaddr, &len)) { return Socket::Address(); }
  return Socket::Address(&tmpaddr, len);
}

/// Returns a random address with a random port inside the given IPv4 or IPv6 range,
/// e.g. "127.0.0.0/24" or "::1/128".
Socket::Address Socket::getRandomIP(const std::string & range, const uint32_t portMin, const uint32_t portMax) {
  size_t pos = range.find('/');
  if (pos == std::string::npos) {
    FAIL_MSG("No valid subnet mask in %s -- could not generate an address!", range.c_str());
    return Socket::Address();
  }

  uint8_t ip[16];
  std::string ipStr = range.substr(0, pos);
  size_t ipLen = 4;
  if (inet_pton(AF_INET, ipStr.c_str(), ip) != 1) {
    ipLen = 16;
    if (inet_pton(AF_INET6, ipStr.c_str(), ip) != 1) {
      FAIL_MSG("Invalid IP address in %s", range.c_str());
      return Socket::Address();
    }
  }

  int prefixLen = std::atoi(range.substr(pos + 1).c_str());
  if (prefixLen < 0 || prefixLen > (int)ipLen * 8) {
    FAIL_MSG("Invalid prefix length in %s", range.c_str());
    return Socket::Address();
  }

  // Keep the network bits, randomise the host bits
  uint8_t rnd[16];
  Util::getRandomBytes(rnd, ipLen);
  for (size_t i = 0; i < ipLen; ++i) {
    int netBits = prefixLen - (int)i * 8;
    uint8_t netMask = netBits >= 8 ? 0xFF : (netBits <= 0 ? 0 : (0xFF << (8 - netBits)) & 0xFF);
    ip[i] = (ip[i] & netMask) | (rnd[i] & ~netMask);
  }

  uint32_t port;
  Util::getRandomBytes(&port, 4);
  port = portMin + (port % (portMax - portMin + 1));

  Socket::Address addr;
  if (ipLen == 4) {
    sockaddr_in res;
    memset(&res, 0, sizeof(res));
    res.sin_family = AF_INET;
    memcpy(&res.sin_addr, ip, 4);
    res.sin_port = htons(port);
    addr.assign((char *)&res, sizeof(res));
  } else {
    sockaddr_in6 res;
    memset(&res, 0, sizeof(res));
    res.sin6_family = AF_INET6;
    memcpy(&res.sin6_addr, ip, 16);
    res.sin6_port = htons(port);
    addr.assign((char *)&res, sizeof(res));
  }

  INSANE_MSG("Generated address: %s", addr.toString().c_str());
  return addr;
}

Socket::Buffer::Buffer(){
  splitter = "\n";
}

/// Returns the amount of elements in the internal std::deque of std::string objects.
/// The back is popped as long as it is empty, first - this way this function is
/// guaranteed to return 0 if the buffer is empty.
unsigned int Socket::Buffer::size(){
  while (data.size() && data.back().empty()) { data.pop_back(); }
  return data.size();
}

/// Returns the amount of total bytes available in the buffer.
size_t Socket::Buffer::bytes() const {
  size_t i = 0;
  for (const auto & it : data) { i += it.size(); }
  return i;
}

/// Returns either the amount of total bytes available in the buffer or max, whichever is smaller.
unsigned int Socket::Buffer::bytes(unsigned int max) const {
  unsigned int i = 0;
  for (std::deque<std::string>::const_iterator it = data.begin(); it != data.end(); ++it) {
    i += (*it).size();
    if (i >= max){return max;}
  }
  return i;
}

/// Returns how many bytes to read until the next splitter, or 0 if none found.
unsigned int Socket::Buffer::bytesToSplit() const {
  unsigned int i = 0;
  for (std::deque<std::string>::const_reverse_iterator it = data.rbegin(); it != data.rend(); ++it) {
    i += (*it).size();
    if ((*it).size() >= splitter.size() && (*it).substr((*it).size() - splitter.size()) == splitter){
      return i;
    }
  }
  return 0;
}

/// Appends this string to the internal std::deque of std::string objects.
/// It is automatically split every BUFFER_BLOCKSIZE bytes and when the splitter string is
/// encountered.
void Socket::Buffer::append(const std::string &newdata){
  append(newdata.data(), newdata.size());
}

/// Helper function that does a short-circuiting string compare
inline bool string_compare(const char *a, const char *b, const size_t len){
  for (size_t i = 0; i < len; ++i){
    if (a[i] != b[i]){return false;}
  }
  return true;
}

/// Appends this data block to the internal std::deque of std::string objects.
/// It is automatically split every BUFFER_BLOCKSIZE bytes and when the splitter string is
/// encountered.
void Socket::Buffer::append(const char *newdata, const unsigned int newdatasize){
  uint32_t i = 0;
  while (i < newdatasize){
    // Splitters can straddle two blocks: finish it in the previous block, so bytesToSplit finds it
    if (splitter.size() > 1 && data.size()) {

      // Blocks too short to hold the start of a splitter joins the block before it
      if (data.size() > 1 && data[0].size() < splitter.size() - 1 &&
          (data[1].size() < splitter.size() ||
           !string_compare(data[1].data() + data[1].size() - splitter.size(), splitter.data(), splitter.size()))) {
        data[1].append(data[0]);
        data.pop_front();
      }
      std::string & prev = data.front();
      for (size_t n = 1; n < splitter.size() && n <= newdatasize - i; ++n) {
        size_t have = splitter.size() - n;
        if (prev.size() >= have && string_compare(prev.data() + prev.size() - have, splitter.data(), have) &&
            string_compare(newdata + i, splitter.data() + have, n)) {
          prev.append(newdata + i, n);
          i += n;
          break;
        }
      }
      if (i >= newdatasize) { break; }
    }
    uint32_t j = 0;
    if (!splitter.size()){
      if (newdatasize - i > BUFFER_BLOCKSIZE){
        j = BUFFER_BLOCKSIZE;
      }else{
        j = newdatasize - i;
      }
    }else{
      while (j + i < newdatasize && j < BUFFER_BLOCKSIZE){
        j++;
        if (j >= splitter.size()){
          if (string_compare(newdata + i + j - splitter.size(), splitter.data(), splitter.size())){
            break;
          }
        }
      }
    }
    if (j){
      data.push_front("");
      data.front().assign(newdata + i, (size_t)j);
      i += j;
    }else{
      FAIL_MSG("Appended an empty string to buffer: aborting!");
      break;
    }
  }
  if (data.size() > 5000){
    WARN_MSG("Warning: After %d new bytes, buffer has %d parts containing over %u bytes!",
             newdatasize, (int)data.size(), bytes(9000));
  }
}

/// Prepends this data block to the internal std::deque of std::string objects.
/// It is _not_ automatically split every BUFFER_BLOCKSIZE bytes.
void Socket::Buffer::prepend(const std::string &newdata){
  data.push_back(newdata);
}

/// Prepends this data block to the internal std::deque of std::string objects.
/// It is _not_ automatically split every BUFFER_BLOCKSIZE bytes.
void Socket::Buffer::prepend(const char *newdata, const unsigned int newdatasize){
  data.push_back(std::string(newdata, (size_t)newdatasize));
}

/// Returns true if at least count bytes are available in this buffer.
bool Socket::Buffer::available(unsigned int count){
  size();
  unsigned int i = 0;
  for (std::deque<std::string>::iterator it = data.begin(); it != data.end(); ++it){
    i += (*it).size();
    if (i >= count){return true;}
  }
  return false;
}

/// Returns true if at least count bytes are available in this buffer.
bool Socket::Buffer::available(unsigned int count) const{
  unsigned int i = 0;
  for (std::deque<std::string>::const_iterator it = data.begin(); it != data.end(); ++it){
    i += (*it).size();
    if (i >= count){return true;}
  }
  return false;
}

/// Removes count bytes from the buffer, erasing them.
void Socket::Buffer::skip(size_t count) {
  size_t i = 0;
  while (data.size()) {
    if (i + data.back().size() <= count) {
      i += data.back().size();
      data.pop_back();
    } else {
      data.back().erase(0, count - i);
      return;
    }
  }
}

/// Removes count bytes from the buffer, returning them by value.
/// Returns an empty string if not all count bytes are available.
std::string Socket::Buffer::remove(size_t count) {
  size();
  if (!available(count)){return "";}
  size_t i = 0;
  std::string ret;
  ret.reserve(count);
  for (std::deque<std::string>::reverse_iterator it = data.rbegin(); it != data.rend(); ++it){
    if (i + (*it).size() < count){
      ret.append(*it);
      i += (*it).size();
      (*it).clear();
    }else{
      ret.append(*it, 0, count - i);
      (*it).erase(0, count - i);
      break;
    }
  }
  return ret;
}

/// Removes count bytes from the buffer, appending them to the given ptr.
/// Does nothing if not all count bytes are available.
void Socket::Buffer::remove(Util::ResizeablePointer & ptr, size_t count) {
  size();
  if (!available(count)){return;}
  unsigned int i = 0;
  for (std::deque<std::string>::reverse_iterator it = data.rbegin(); it != data.rend(); ++it){
    if (i + (*it).size() < count){
      ptr.append(*it);
      i += (*it).size();
      (*it).clear();
    }else{
      ptr.append(it->data(), count - i);
      (*it).erase(0, count - i);
      break;
    }
  }
}

/// Copies count bytes from the buffer, returning them by value.
/// Returns an empty string if not all count bytes are available.
std::string Socket::Buffer::copy(size_t count) {
  size();
  if (!available(count)){return "";}
  unsigned int i = 0;
  std::string ret;
  ret.reserve(count);
  for (std::deque<std::string>::const_reverse_iterator it = data.rbegin(); it != data.rend(); ++it) {
    if (i + (*it).size() < count){
      ret.append(*it);
      i += (*it).size();
    }else{
      ret.append(*it, 0, count - i);
      break;
    }
  }
  return ret;
}

/// Copies up to count bytes from the buffer, appending them to the given ptr.
/// Returns actual data copied, which may be a short count.
size_t Socket::Buffer::copy(Util::ResizeablePointer & ptr, size_t count) {
  size_t i = 0;
  ptr.allocate(ptr.size() + count);
  for (std::deque<std::string>::reverse_iterator it = data.rbegin(); it != data.rend(); ++it) {
    size_t toAppend = it->size();
    if (i + toAppend > count) { toAppend = count - i; }
    ptr.append(it->data(), toAppend);
    i += toAppend;
    if (i >= count) { return i; }
  }
  return i;
}

/// Copies count bytes from the buffer, returning them by value.
/// Returns an empty string if not all count bytes are available.
/// Gets a reference to the back of the internal std::deque of std::string objects.
std::string &Socket::Buffer::get(){
  size();
  static std::string empty;
  if (data.size() > 0){
    return data.back();
  }else{
    return empty;
  }
}

/// Completely empties the buffer
void Socket::Buffer::clear(){
  data.clear();
}

bool Socket::Buffer::compact(){
  size_t preSize = size();
  size_t preBytes = bytes(0xFFFFFFFFull);

  size_t compactSize = 4096; // 4k chunks
  if (preBytes > 4194304){ // more than 4MiB of data
    compactSize = 8192; // 8k chunks
    if (preBytes > 16777216){ // more than 16MiB of data
      compactSize = 16384; // 16k chunks
      if (preBytes > 33554432){ // more than 32MiB of data
        compactSize = 32768; // 32k chunks
        if (preBytes > 268435456){ // more than 256MiB of data
          FAIL_MSG("Disconnecting socket with buffer containing more than 256MiB of data!");
          return false; // Abort!
        }
      }
    }
  }


  bool changed = false;
  for (std::deque<std::string>::reverse_iterator it = data.rbegin(); it != data.rend(); ++it){
    if (it->size() < compactSize){
      it->reserve(compactSize);
      std::deque<std::string>::reverse_iterator currIt = it;
      ++it;
      while (currIt->size() < compactSize && it != data.rend()){
        changed = true;
        currIt->append(*it);
        it->clear();
        if (currIt->size() >= compactSize){break;}
        ++it;
      }
      if (it == data.rend()){break;}
    }
  }
  if (!changed){
    FAIL_MSG("Disconnecting socket due to socket buffer compacting failure");
    return false;
  }
  while (changed){
    changed = false;
    for (std::deque<std::string>::iterator it = data.begin(); it != data.end(); ++it){
      if (!it->size()){
        data.erase(it);
        changed = true;
        break;
      }
    }
  }

  size_t postSize = size();
  WARN_MSG("Compacted a %zub socket buffer of %zu parts into %zu parts", preBytes, preSize, postSize);
  return true;
}

void Socket::Connection::setBoundAddr(){
  lAddr.clear();
  // If a bound address was set through environment (e.g. HTTPS output), restore it from there.
  char *envbound = getenv("MIST_BOUND_ADDR");
  if (envbound) {
    std::deque<Socket::Address> matches = Socket::getAddrs(envbound, 0);
    if (matches.size()) { lAddr = matches.front(); }
  }

  // If we can't read the address, don't try
  if (!isTrueSocket){return;}

  // Otherwise, read from socket pointer. Works for both SSL and non-SSL sockets, and real sockets passed as fd's, but not for non-sockets (duh)
  lAddr = getSocketName(getSocket());
  rAddr = getPeerName(getSocket());
}

// Cleans up the socket by dropping the connection.
// Does not call close because it calls shutdown, which would destroy any copies of this socket too.
Socket::Connection::~Connection(){
  unlock();
  drop();
}

/// Create a new base socket. This is a basic constructor for converting any valid socket to a
/// Socket::Connection. \param sockNo Integer representing the socket to convert.
Socket::Connection::Connection(int sockNo){
  clear();
  open(sockNo, sockNo);
}// Socket::Connection basic constructor

/// Creates a socket cloned from the given file descriptor, rather than using it directly.
Socket::Connection::Connection(Socket::clone, int sockNo) {
  clear();
  open(Socket::clone{}, sockNo);
} // Socket::Connection basic constructor

/// Open from existing socket connection.
/// Closes any existing connections and resets all internal values beforehand.
/// Simply calls open(sockNo, sockNo) internally.
void Socket::Connection::open(int sockNo){
  open(sockNo, sockNo);
}

/// Simulate a socket using two file descriptors.
/// \param write The filedescriptor to write to.
/// \param read The filedescriptor to read from.
Socket::Connection::Connection(int write, int read){
  clear();
  open(write, read);
}// Socket::Connection basic constructor

/// Opens a socket cloned from the given file descriptor, rather than using it directly.
void Socket::Connection::open(Socket::clone, int sockNo) {
  drop();
  clear();
  int newSock = dup(sockNo);
  open(newSock, newSock);
  doShutdown = false;
}

/// Open from two existing file descriptors.
/// Closes any existing connections and resets all internal values beforehand.
void Socket::Connection::open(int write, int read){
  drop();
  clear();
  sSend = write;
  isTrueSocket = Socket::checkTrueSocket(sSend);
  // If read/write ends mismatch and the write end is not a network socket, track separately
  if (write != read && !isTrueSocket) {
    sRecv = read;
  } else {
    sRecv = -1;
  }
  blocking = isFDBlocking(sSend);
  setBoundAddr();
}

void Socket::Connection::clear(){
  blocking = true;
  doShutdown = true;
  chunkedMode = false;
  isLocked = false;
  sSend = -1;
  sRecv = -1;
  isTrueSocket = false;
  up = 0;
  down = 0;
  conntime = Util::bootSecs();
  Error = false;
  skipCount = 0;
  rAddr.clear();
#ifdef SSL
  sslConnected = false;
  server_fd = 0;
  ssl = 0;
  conf = 0;
  ctr_drbg = 0;
  entropy = 0;
#endif
}

/// Create a new disconnected base socket. This is a basic constructor for placeholder purposes.
/// A socket created like this is always disconnected and should/could be overwritten at some point.
Socket::Connection::Connection(){
  clear();
}// Socket::Connection basic constructor

void Socket::Connection::resetCounter(){
  up = 0;
  down = 0;
}

void Socket::Connection::addUp(const uint32_t i){
  up += i;
}

void Socket::Connection::addDown(const uint32_t i){
  down += i;
}

/// Set this socket to be blocking (true) or nonblocking (false).
void Socket::Connection::setBlocking(bool _blocking) {
  blocking = _blocking;
#ifdef SSL
  if (sslConnected){
    if (server_fd->fd >= 0){setFDBlocking(server_fd->fd, blocking);}
    return;
  }
#endif
  if (sSend >= 0){setFDBlocking(sSend, blocking);}
  if (sRecv >= 0 && sSend != sRecv){setFDBlocking(sRecv, blocking);}
}

/// Set this socket to be blocking (true) or nonblocking (false).
bool Socket::Connection::isBlocking(){
  return blocking;
}

/// Close connection. The internal socket is closed and then set to -1.
/// If the connection is already closed, nothing happens.
/// This function calls shutdown, thus making the socket unusable in all other
/// processes as well. Do not use on shared sockets that are still in use.
void Socket::Connection::close(){
  if (sSend != -1 && doShutdown) { shutdown(sSend, SHUT_RDWR); }
  drop();
}// Socket::Connection::close

/// Close connection. The internal socket is closed and then set to -1.
/// If the connection is already closed, nothing happens.
/// This function does *not* call shutdown, allowing continued use in other
/// processes.
void Socket::Connection::drop(){
  upBuffer.clear();
#ifdef SSL
  if (sslConnected){
    sslConnected = false;
    DONTEVEN_MSG("SSL close");
    if (ssl) {
      mbedtls_ssl_close_notify(ssl);
      mbedtls_ssl_free(ssl);
      delete ssl;
      ssl = 0;
    }
    if (conf){
      mbedtls_ssl_config_free(conf);
      delete conf;
      conf = 0;
    }
    if (ctr_drbg){
      mbedtls_ctr_drbg_free(ctr_drbg);
      delete ctr_drbg;
      ctr_drbg = 0;
    }
    if (entropy){
      mbedtls_entropy_free(entropy);
      delete entropy;
      entropy = 0;
    }
    if (server_fd) {
      int prevFd = server_fd->fd;
      for (auto cb : closeCallbacks) { cb(prevFd); }
      closeCallbacks.clear();
      mbedtls_net_free(server_fd);
      delete server_fd;
      server_fd = 0;
    }
    return;
  }
#endif
  if (connected()){
    if (sSend != -1){
      HIGH_MSG("Socket %d closed", sSend);
      int prevFd = sSend;
      errno = EINTR;
      while (::close(sSend) != 0 && errno == EINTR){}
      if (sRecv == sSend){sRecv = -1;}
      sSend = -1;
      for (auto cb : closeCallbacks) { cb(prevFd); }
    }
    if (sRecv != -1){
      int prevFd = sRecv;
      errno = EINTR;
      while (::close(sRecv) != 0 && errno == EINTR){}
      sRecv = -1;
      for (auto cb : closeCallbacks) { cb(prevFd); }
    }
    closeCallbacks.clear();
  }
}// Socket::Connection::drop

bool Socket::Connection::lock() {
  if (isLocked) { return true; }
  return isLocked = !flock(getSocket(), LOCK_EX | LOCK_NB);
}

void Socket::Connection::unlock() {
  if (isLocked) {
    flock(getSocket(), LOCK_UN | LOCK_NB);
    isLocked = false;
  }
}

/// Registers a callback function that will be called when the file descriptor(s) of this socket are closed
void Socket::Connection::onClose(std::function<void(int)> cb) {
  closeCallbacks.push_back(cb);
}

/// Returns internal socket number, defaulting to the write-end if they differ.
int Socket::Connection::getSocket() const {
#ifdef SSL
  if (sslConnected){return server_fd->fd;}
#endif
  if (sSend != -1){return sSend;}
  return sRecv;
}

/// Returns internal socket number, defaulting to the read-end if they differ.
int Socket::Connection::getReadSocket() const {
#ifdef SSL
  if (sslConnected) { return server_fd->fd; }
#endif
  if (sRecv != -1) { return sRecv; }
  return sSend;
}

/// Returns non-piped internal socket number.
int Socket::Connection::getPureSocket(){
#ifdef SSL
  if (sslConnected){return server_fd->fd;}
#endif
  if (!isTrueSocket){return -1;}
  return sSend;
}

/// Returns a string describing the last error that occurred.
/// Only reports errors if an error actually occurred - returns the host address or empty string
/// otherwise.
std::string Socket::Connection::getError(){
  return lastErr;
}

/// Sets the doShutdown flag to false.
void Socket::Connection::preventShutdown() {
  doShutdown = false;
}

/// Create a new Unix Socket. This socket will (try to) connect to the given address right away.
/// \param address String containing the location of the Unix socket to connect to.
/// \param nonblock Whether the socket should be nonblocking. False by default.
Socket::Connection::Connection(std::string address, bool nonblock){
  clear();
  open(address, nonblock);
}// Socket::Connection Unix Constructor

/// Open Unix connection.
/// Closes any existing connections and resets all internal values beforehand.
void Socket::Connection::open(std::string address, bool nonblock){
  drop();
  clear();
  isTrueSocket = true;
  sSend = socket(PF_UNIX, SOCK_STREAM, 0);
  if (sSend < 0){
    lastErr = strerror(errno);
    FAIL_MSG("Could not create socket! Error: %s", lastErr.c_str());
    return;
  }
  sockaddr_un addr;
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, address.c_str(), address.size() + 1);
  int r = connect(sSend, (sockaddr *)&addr, sizeof(addr));
  if (r == 0){
    if (nonblock){
      int flags = fcntl(sSend, F_GETFL, 0);
      flags |= O_NONBLOCK;
      fcntl(sSend, F_SETFL, flags);
    }
    blocking = !nonblock;
  }else{
    lastErr = strerror(errno);
    FAIL_MSG("Could not connect to %s! Error: %s", address.c_str(), lastErr.c_str());
    close();
  }
}

#ifdef SSL
/// Local-only function for debugging SSL sockets
static void my_debug(void *ctx, int level, const char *file, int line, const char *str){
  ((void)level);
  fprintf((FILE *)ctx, "%s:%04d: %s", file, line, str);
  fflush((FILE *)ctx);
}

#if HAVE_UPSTREAM_MBEDTLS_SRTP
#if MBEDTLS_VERSION_MAJOR > 2
static void dumpSecrets(void *user, mbedtls_ssl_key_export_type type, const unsigned char *ms, size_t,
                        const unsigned char client_random[32], const unsigned char server_random[32],
                        mbedtls_tls_prf_types tls_prf_type) {
#else
static int dumpSecrets(void *user, const unsigned char *ms, const unsigned char *, size_t, size_t, size_t,
                       const unsigned char client_random[32], const unsigned char server_random[32],
                       mbedtls_tls_prf_types tls_prf_type) {
#endif

  FILE *f = fopen(getenv("SSLKEYLOGFILE"), "a");
#if MBEDTLS_VERSION_MAJOR == 2
  if (!f) return 0;
#else
  if (!f) return;
#endif
  const char *label = "CLIENT_RANDOM";
#if MBEDTLS_VERSION_MAJOR > 2
  switch (type) {
    case MBEDTLS_SSL_KEY_EXPORT_TLS12_MASTER_SECRET: label = "CLIENT_RANDOM"; break;
    case MBEDTLS_SSL_KEY_EXPORT_TLS1_3_CLIENT_HANDSHAKE_TRAFFIC_SECRET:
      label = "CLIENT_HANDSHAKE_TRAFFIC_SECRET";
      break;
    case MBEDTLS_SSL_KEY_EXPORT_TLS1_3_SERVER_HANDSHAKE_TRAFFIC_SECRET:
      label = "SERVER_HANDSHAKE_TRAFFIC_SECRET";
      break;
    case MBEDTLS_SSL_KEY_EXPORT_TLS1_3_CLIENT_APPLICATION_TRAFFIC_SECRET: label = "CLIENT_TRAFFIC_SECRET_0"; break;
    case MBEDTLS_SSL_KEY_EXPORT_TLS1_3_SERVER_APPLICATION_TRAFFIC_SECRET: label = "SERVER_TRAFFIC_SECRET_0"; break;
    default: fclose(f); return;
  }
#endif
  fprintf(f, "%s ", label);
  for (int i = 0; i < 32; i++) { fprintf(f, "%02x", client_random[i]); }
  fprintf(f, " ");
  for (int i = 0; i < 48; i++) { fprintf(f, "%02x", ms[i]); }
  fprintf(f, "\r\n");
  fclose(f);
#if MBEDTLS_VERSION_MAJOR == 2
  return 0;
#endif
}
#endif

/// Takes a just-accepted socket and SSL-ifies it.
bool Socket::Connection::sslAccept(mbedtls_ssl_config * sslConf, mbedtls_ctr_drbg_context * dbgCtx){
  int ret;
  server_fd = new mbedtls_net_context;
  mbedtls_net_init(server_fd);
  server_fd->fd = getSocket();

  ssl = new mbedtls_ssl_context;
  mbedtls_ssl_init(ssl);
  if ((ret = mbedtls_ctr_drbg_reseed(dbgCtx, (const unsigned char *)"child", 5)) != 0){
    FAIL_MSG("Could not reseed");
    close();
    return false;
  }

#if HAVE_UPSTREAM_MBEDTLS_SRTP && MBEDTLS_VERSION_MAJOR == 2
  if (getenv("SSLKEYLOGFILE")) { mbedtls_ssl_conf_export_keys_ext_cb(&ssl_conf, dumpSecrets, this); }
#endif
#if MBEDTLS_VERSION_MAJOR > 2
  if (getenv("SSLKEYLOGFILE")) { mbedtls_ssl_set_export_keys_cb(ssl, dumpSecrets, this); }
#endif

  // Set up the SSL connection
  if ((ret = mbedtls_ssl_setup(ssl, sslConf)) != 0){
    FAIL_MSG("Could not set up SSL connection");
    close();
    return false;
  }

  // Inform mbedtls how we'd like to use the connection (uses default bio handlers)
  // We tell it to use non-blocking IO here
  mbedtls_net_set_nonblock(server_fd);
  blocking = false;
  mbedtls_ssl_set_bio(ssl, server_fd, mbedtls_net_send, mbedtls_net_recv, NULL);
  // do the SSL handshake
  while ((ret = mbedtls_ssl_handshake(ssl)) != 0){
    if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE){
      char error_buf[200];
      mbedtls_strerror(ret, error_buf, 200);
      WARN_MSG("Could not handshake, SSL error: %s (%d)", error_buf, ret);
      close();
      return false;
    }else{
      Util::sleep(20);
    }
  }
  sslConnected = true;
  HIGH_MSG("Started SSL connection handler");
  return true;
}

#endif

/// Create a new TCP Socket. This socket will (try to) connect to the given host/port right away.
/// \param host String containing the hostname to connect to.
/// \param port String containing the port to connect to.
/// \param nonblock Whether the socket should be nonblocking.
Socket::Connection::Connection(std::string host, int port, bool nonblock, bool with_ssl){
  clear();
  open(host, port, nonblock, with_ssl);
}

/// Open TCP connection.
/// Closes any existing connections and resets all internal values beforehand.
void Socket::Connection::open(std::string host, int port, bool nonblock, bool with_ssl, const std::string & hostname) {
  drop();
  clear();
  if (with_ssl){
#ifdef SSL
    mbedtls_debug_set_threshold(0);
    server_fd = new mbedtls_net_context;
    ssl = new mbedtls_ssl_context;
    conf = new mbedtls_ssl_config;
    ctr_drbg = new mbedtls_ctr_drbg_context;
    entropy = new mbedtls_entropy_context;
    mbedtls_net_init(server_fd);
    mbedtls_ssl_init(ssl);
    mbedtls_ssl_config_init(conf);
    mbedtls_ctr_drbg_init(ctr_drbg);
    mbedtls_entropy_init(entropy);
    DONTEVEN_MSG("SSL init");
    if (mbedtls_ctr_drbg_seed(ctr_drbg, mbedtls_entropy_func, entropy, (const unsigned char *)"meow", 4) != 0){
      lastErr = "SSL socket init failed";
      FAIL_MSG("SSL socket init failed");
      close();
      return;
    }
    DONTEVEN_MSG("SSL connect");
#endif
  }

  isTrueSocket = true;
  struct addrinfo *result, *rp, hints;
  std::stringstream ss;
  ss << port;

  memset(&hints, 0, sizeof(struct addrinfo));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_ADDRCONFIG;
  int s = getaddrinfo(host.c_str(), ss.str().c_str(), &hints, &result);
  if (s != 0){
    lastErr = gai_strmagic(s);
    FAIL_MSG("Could not connect to %s:%i! Error: %s", host.c_str(), port, lastErr.c_str());
    close();
    return;
  }

  lastErr = "";
  for (rp = result; rp; rp = rp->ai_next){
    sSend = socket(rp->ai_family, SOCK_STREAM, rp->ai_protocol);
    if (sSend < 0){continue;}
    setFDBlocking(sSend, false);
    blocking = false;
    //Ensure we can handle interrupted system call case
    int ret = 0;
    do{
      ret = connect(sSend, rp->ai_addr, rp->ai_addrlen);
    }while(ret && errno == EINTR);
    int sockErr;
    socklen_t sockErrLen = sizeof sockErr;
    sockErr = errno;
    size_t waitTime = 5;
    while (ret && sockErr == EINPROGRESS && waitTime){
      struct timeval timeout;
      timeout.tv_sec = 1;
      timeout.tv_usec = 0;
      fd_set wList, eList;
      FD_ZERO(&wList);
      FD_ZERO(&eList);
      FD_SET(sSend, &wList);
      FD_SET(sSend, &eList);
      int r = select(sSend+1,NULL,&wList,&eList,&timeout);
      if (r < 0 && errno != EINTR){
        sockErr = errno;
        break;
      }
      if (r > 0){
        getsockopt(sSend, SOL_SOCKET, SO_ERROR, &sockErr, &sockErrLen);
        ret = sockErr;
      }
      --waitTime;
    }
    if (!ret){
      HIGH_MSG("Connect success!");
      rAddr.assign(rp->ai_addr, rp->ai_addrlen);
      setBlocking(!nonblock);
      break;
    }
    if (!waitTime){
      HIGH_MSG("Connect timeout!");
      lastErr += "connect timeout";
    }else{
      HIGH_MSG("Connect error: %s", strerror(sockErr));
      lastErr += strerror(sockErr);
    }
    ::close(sSend);
  }
  freeaddrinfo(result);

  if (rp == 0){
    FAIL_MSG("Could not connect to %s! Error: %s", host.c_str(), lastErr.c_str());
    close();
    return;
  }
  int optval = 1;
  setsockopt(sSend, SOL_SOCKET, SO_KEEPALIVE, &optval, sizeof(optval));
  setBoundAddr();

  if (with_ssl){
#ifdef SSL
    server_fd->fd = sSend;
    sSend = -1;
    int ret = 0;
    if ((ret = mbedtls_ssl_config_defaults(conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                           MBEDTLS_SSL_PRESET_DEFAULT)) != 0){
      char estr[200];
      mbedtls_strerror(ret, estr, 200);
      lastErr = estr;
      FAIL_MSG("SSL config failed: %d: %s", ret, lastErr.c_str());
      close();
      return;
    }
    mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(conf, mbedtls_ctr_drbg_random, ctr_drbg);
    mbedtls_ssl_conf_dbg(conf, my_debug, stderr);

#if HAVE_UPSTREAM_MBEDTLS_SRTP && MBEDTLS_VERSION_MAJOR == 2
    if (getenv("SSLKEYLOGFILE")){
      mbedtls_ssl_conf_export_keys_ext_cb(&ssl_conf, dumpSecrets, this);
    }
#endif
#if MBEDTLS_VERSION_MAJOR > 2
    if (getenv("SSLKEYLOGFILE")){
      mbedtls_ssl_set_export_keys_cb(ssl, dumpSecrets, this);
    }
#endif

    if ((ret = mbedtls_ssl_setup(ssl, conf)) != 0){
      char estr[200];
      mbedtls_strerror(ret, estr, 200);
      lastErr = estr;
      FAIL_MSG("SSL setup error %d: %s", ret, lastErr.c_str());
      close();
      return;
    }
    if (hostname.size()) {
      ret = mbedtls_ssl_set_hostname(ssl, hostname.c_str());
    } else {
      ret = mbedtls_ssl_set_hostname(ssl, host.c_str());
    }
    if (ret != 0) {
      char estr[200];
      mbedtls_strerror(ret, estr, 200);
      lastErr = estr;
      FAIL_MSG("SSL setup error %d: %s", ret, lastErr.c_str());
      close();
      return;
    }
    mbedtls_ssl_set_bio(ssl, server_fd, mbedtls_net_send, mbedtls_net_recv, NULL);
    while ((ret = mbedtls_ssl_handshake(ssl)) != 0){
      if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE){
        char estr[200];
        mbedtls_strerror(ret, estr, 200);
        lastErr = estr;
        FAIL_MSG("SSL handshake error %d: %s", ret, lastErr.c_str());
        close();
        return;
      }
    }
    sslConnected = true;
    DONTEVEN_MSG("SSL connect success");
    return;
#endif
    FAIL_MSG("Attempted to open SSL socket without SSL support compiled in!");
    return;
  }
}

/// Changes the write file descriptor of the socket to fd, closing fd.
/// Closes the existing write file descriptor if it differs from the read file descriptor.
void Socket::Connection::setWriteFd(int fd) {
  if (sSend != -1) {
    int r;
    do { r = dup2(fd, sSend); } while (r == -1 && (errno == EBUSY || errno == EINTR));
    if (r == -1) { close(); }
    ::close(fd);
  } else {
    sSend = fd;
  }
  blocking = isFDBlocking(sSend);
  setBoundAddr();
}

/// Returns the connected-state for this socket.
/// Note that this function might be slightly behind the real situation.
/// The connection status is updated after every read/write attempt, when errors occur
/// and when the socket is closed manually.
/// \returns True if socket is connected, false otherwise.
bool Socket::Connection::connected() const{
#ifdef SSL
  if (sslConnected){return true;}
#endif
  return (sSend >= 0) || (sRecv >= 0);
}

/// Returns the Util::bootSecs time this socket was connected.
unsigned int Socket::Connection::connTime(){
  return conntime;
}

/// Returns total amount of bytes sent.
uint64_t Socket::Connection::dataUp(){
  return up;
}

/// Returns total amount of bytes received.
uint64_t Socket::Connection::dataDown(){
  return down;
}

/// Updates the downbuffer internal variable.
/// Returns true if new data was received, false otherwise.
bool Socket::Connection::spool(bool strictMode){
  /// \todo Provide better mechanism to prevent overbuffering.
  if (!strictMode && downbuffer.size() > 5000){
    if (!downbuffer.compact()){
      close();
      return false;
    }
    return true;
  }else{
    return iread(downbuffer);
  }
}

bool Socket::Connection::peek(){
  /// clear buffer
  downbuffer.clear();
  return iread(downbuffer, MSG_PEEK);
}

/// Returns a reference to the download buffer.
Socket::Buffer &Socket::Connection::Received(){
  return downbuffer;
}

size_t Socket::Connection::sendingBlocked(size_t max) const {
  return upBuffer.bytes(max);
}

/// Returns a reference to the download buffer.
const Socket::Buffer &Socket::Connection::Received() const{
  return downbuffer;
}

/// Sends (raw) data immediately if blocking, buffers it for later (if needed) when non-blocking.
/// Does nothing if the socket is (no longer) connected
void Socket::Connection::send(const char *data, size_t len) {
  if (!blocking) {
    // If we already have data in the buffer, attempt to write it first
    while (upBuffer.size() && connected()) {
      std::string & B = upBuffer.get();
      size_t written = iwrite(B.data(), B.size());
      // If we can't write, stop writing
      if (!written) { break; }
      B.erase(0, written);
      // If the write was partial, stop writing
      if (B.size()) { break; }
    }
    // Abort if the connection isn't open (anymore), or we have nothing to write
    if (!connected() || !len) { return; }
    if (upBuffer.size()) {
      INFO_MSG("%zu bytes left in buffer, buffering %zu more", (size_t)upBuffer.bytes(0xFFFFFFFFull), len);
      upBuffer.splitter.clear();
      upBuffer.append(data, len);
      return;
    }
  }

  // Let's not write nothing, shall we?
  if (!len) { return; }

  // Attempt to send the (new) data immediately without buffering
  size_t i = 0;
  do {
    size_t written = iwrite(data + i, std::min(len - i, (size_t)SOCKETSIZE));
    if (i + written < len && !blocking) {
      // Socket full? Buffer the rest, if non-blocking
      INFO_MSG("Socket full - buffering %zu bytes", len - i);
      upBuffer.append(data + i + written, len - i - written);
      break;
    }
    i += written;
  } while (i < len && connected());
}

/// Sends (potentially chunked) data immediately if blocking, buffers it for later (if needed) when non-blocking.
void Socket::Connection::SendNow(const char *data, size_t len) {
  if (chunkedMode) {
    // No length? Send end-of-chunked-mode, and exit chunked mode
    if (!len) {
      send("0\r\n\r\n", 5);
      chunkedMode = false;
      return;
    }
    // Non-zero length -> prepend the length in hex format
    size_t offset = 8;
    size_t t_size = len;
    char lenChars[] = "00000000\r\n";
    while (t_size && offset < 9) {
      lenChars[--offset] = "0123456789abcdef"[t_size & 0xf];
      t_size >>= 4;
    }
    // Send the string we generated with the hex length and newline
    send(lenChars + offset, 10 - offset);
  }
  // Send the actual data (both chunked and non-chunked mode)
  send(data, len);
  // Send the final newline if in chunked mode
  if (chunkedMode) { send("\r\n", 2); }
}

/// Sends (potentially chunked) data immediately if blocking, buffers it for later (if needed) when non-blocking.
void Socket::Connection::SendNow(const char *data) {
  SendNow(data, strlen(data));
}

/// Sends (potentially chunked) data immediately if blocking, buffers it for later (if needed) when non-blocking.
void Socket::Connection::SendNow(const std::string & data) {
  SendNow(data.data(), data.size());
}

void Socket::Connection::skipBytes(uint32_t byteCount){
  INFO_MSG("Skipping first %" PRIu32 " bytes going to socket", byteCount);
  skipCount = byteCount;
}

/// Incremental write call. This function tries to write len bytes to the socket from the buffer,
/// returning the amount of bytes it actually wrote.
/// \param buffer Location of the buffer to write from.
/// \param len Amount of bytes to write.
/// \returns The amount of bytes actually written.
unsigned int Socket::Connection::iwrite(const void *buffer, int len){
#ifdef SSL
  if (sslConnected){
    DONTEVEN_MSG("SSL iwrite");
    if (!connected() || len < 1){return 0;}
    int r;
    r = mbedtls_ssl_write(ssl, (const unsigned char *)buffer, len);
    if (r < 0){
      switch (errno){
      case MBEDTLS_ERR_SSL_WANT_WRITE: return 0; break;
      case MBEDTLS_ERR_SSL_WANT_READ: return 0; break;
      case EWOULDBLOCK: return 0; break;
      case EINTR: return 0; break;
      default:
        Error = true;
        lastErr = strerror(errno);
        INSANE_MSG("Could not iwrite data! Error: %s", lastErr.c_str());
        close();
        return 0;
        break;
      }
    }
    if (r == 0 && (sSend >= 0)){
      DONTEVEN_MSG("Socket closed by remote");
      close();
    }
    up += r;
    return r;
  }
#endif
  if (!connected() || len < 1){return 0;}
  if (skipCount){
    // We have bytes to skip writing.
    // Pretend we write them, but don't really.
    if (len <= skipCount){
      skipCount -= len;
      return len;
    }else{
      unsigned int toSkip = skipCount;
      skipCount = 0;
      return iwrite((((char *)buffer) + toSkip), len - toSkip) + toSkip;
    }
  }
  int r;
  if (isTrueSocket){
    r = ::send(sSend, buffer, len, 0);
  }else{
    r = ::write(sSend, buffer, len);
  }
  if (r < 0){
    switch (errno){
    case EWOULDBLOCK: return 0; break;
    case EINTR: return 0; break;
    default:
      Error = true;
      lastErr = strerror(errno);
      INSANE_MSG("Could not iwrite data! Error: %s", lastErr.c_str());
      close();
      return 0;
      break;
    }
  }
  if (r == 0 && (sSend >= 0)){
    DONTEVEN_MSG("Socket closed by remote");
    close();
  }
  up += r;
  return r;
}// Socket::Connection::iwrite

/// Incremental read call. This function tries to read len bytes to the buffer from the socket,
/// returning the amount of bytes it actually read.
/// \param buffer Location of the buffer to read to.
/// \param len Amount of bytes to read.
/// \param flags Flags to use in the recv call. Ignored on fake sockets.
/// \returns The amount of bytes actually read.
int Socket::Connection::iread(void *buffer, int len, int flags){
#ifdef SSL
  if (sslConnected){
    DONTEVEN_MSG("SSL iread");
    if (!connected() || len < 1){return 0;}
    int r;
    /// \TODO Flags ignored... Bad.
    r = mbedtls_ssl_read(ssl, (unsigned char *)buffer, len);
    if (r < 0){
      switch (errno){
      case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:
        close();
        return 0;
        break;
      case MBEDTLS_ERR_SSL_WANT_WRITE: return 0; break;
      case MBEDTLS_ERR_SSL_WANT_READ: return 0; break;
      case EWOULDBLOCK: return 0; break;
      case EINTR: return 0; break;
      default:
        Error = true;
        char estr[200];
        mbedtls_strerror(r, estr, 200);
        lastErr = estr;
        INFO_MSG("Read returns %d: %s (%s)", r, estr, lastErr.c_str());
        close();
        return 0;
        break;
      }
    }
    if (r == 0){
      DONTEVEN_MSG("Socket closed by remote");
      close();
    }
    down += r;
    return r;
  }
#endif
  if (!connected() || len < 1){return 0;}
  int r;
  if (sRecv != -1 || !isTrueSocket){
    r = read(sRecv != -1 ? sRecv : sSend, buffer, len);
  }else{
    r = recv(sSend, buffer, len, flags);
  }
  if (r < 0){
    switch (errno){
    case EWOULDBLOCK: return 0; break;
    case EINTR: return 0; break;
    default:
      Error = true;
      lastErr = strerror(errno);
      INSANE_MSG("Could not iread data! Error: %s", lastErr.c_str());
      close();
      return 0;
      break;
    }
  }
  if (r == 0){
    DONTEVEN_MSG("Socket closed by remote");
    close();
  }
  down += r;
  return r;
}// Socket::Connection::iread

/// Read call that is compatible with Socket::Buffer.
/// Data is read using iread (which is nonblocking if the Socket::Connection itself is),
/// then appended to end of buffer.
/// \param buffer Socket::Buffer to append data to.
/// \param flags Flags to use in the recv call. Ignored on fake sockets.
/// \return True if new data arrived, false otherwise.
bool Socket::Connection::iread(Buffer &buffer, int flags){
  char cbuffer[BUFFER_BLOCKSIZE];
  int num = iread(cbuffer, BUFFER_BLOCKSIZE, flags);
  if (num < 1){return false;}
  buffer.append(cbuffer, num);
  return true;
}// iread

/// Incremental write call that is compatible with std::string.
/// Data is written using iwrite (which is nonblocking if the Socket::Connection itself is),
/// then removed from front of buffer.
/// \param buffer std::string to remove data from.
/// \return True if more data was sent, false otherwise.
bool Socket::Connection::iwrite(std::string &buffer){
  if (buffer.size() < 1){return false;}
  unsigned int tmp = iwrite((void *)buffer.c_str(), buffer.size());
  if (!tmp){return false;}
  buffer = buffer.substr(tmp);
  return true;
}// iwrite

/// Gets hostname for connection, if available.
std::string Socket::Connection::getHost() const{
  return rAddr.host();
}

/// Gets locally bound host for connection, if available.
std::string Socket::Connection::getBoundAddress() const{
  return lAddr.host();
}

/// Gets binary IPv6 address for connection, if available.
/// Guaranteed to be either empty or 16 bytes long.
std::string Socket::Connection::getBinHost() const{
  if (!*this || !isTrueSocket) { return ""; }
  return rAddr.binForm();
}

/// Sets hostname for connection manually.
/// Overwrites the detected host, thus possibly making it incorrect.
void Socket::Connection::setHost(std::string host){
  if (host == "PIPE") {
    rAddr.clear();
    return;
  }
  std::deque<Socket::Address> candidates = Socket::getAddrs(host, 0);
  if (candidates.size()) {
    rAddr = candidates.front();
  } else {
    rAddr.clear();
  }
}

/// Returns true if these sockets are the same socket.
/// Does not check the internal stats - only the socket itself.
bool Socket::Connection::operator==(const Connection &B) const{
  return sSend == B.sSend && sRecv == B.sRecv;
}

/// Returns true if these sockets are not the same socket.
/// Does not check the internal stats - only the socket itself.
bool Socket::Connection::operator!=(const Connection &B) const{
  return sSend != B.sSend || sRecv != B.sRecv;
}

/// Returns true if the socket is valid.
/// Aliases for Socket::Connection::connected()
Socket::Connection::operator bool() const{
  return connected();
}

// Copy constructor
Socket::Connection::Connection(const Connection &rhs){
  clear();
  if (!rhs){return;}
#if DEBUG >= DLVL_DEVEL
#ifdef SSL
  HIGH_MSG("Copying %s socket", rhs.sslConnected ? "SSL" : "regular");
#else
  HIGH_MSG("Copying regular socket");
#endif
#endif
  conntime = rhs.conntime;
  isTrueSocket = rhs.isTrueSocket;
  lAddr = rhs.lAddr;
  rAddr = rhs.rAddr;
  lastErr = rhs.lastErr;
  up = rhs.up;
  down = rhs.down;
  downbuffer = rhs.downbuffer;
#ifdef SSL
  if (!rhs.sslConnected){
#endif
    if (rhs.sSend >= 0){sSend = dup(rhs.sSend);}
    if (rhs.sRecv >= 0){sRecv = dup(rhs.sRecv);}
#if DEBUG >= DLVL_DEVEL
    HIGH_MSG("Socket original = (%d / %d), copy = (%d / %d)", rhs.sSend, rhs.sRecv, sSend, sRecv);
#endif
#ifdef SSL
  }
#endif
}

// Assignment constructor
Socket::Connection &Socket::Connection::operator=(const Socket::Connection &rhs){
  drop();
  clear();
  if (!rhs){return *this;}
#if DEBUG >= DLVL_DEVEL
#ifdef SSL
  HIGH_MSG("Assigning %s socket", rhs.sslConnected ? "SSL" : "regular");
#else
  HIGH_MSG("Assigning regular socket");
#endif
#endif
  conntime = rhs.conntime;
  isTrueSocket = rhs.isTrueSocket;
  lAddr = rhs.lAddr;
  rAddr = rhs.rAddr;
  lastErr = rhs.lastErr;
  up = rhs.up;
  down = rhs.down;
  downbuffer = rhs.downbuffer;
#ifdef SSL
  if (!rhs.sslConnected){
#endif
    if (rhs.sSend >= 0){sSend = dup(rhs.sSend);}
    if (rhs.sRecv >= 0){sRecv = dup(rhs.sRecv);}
#if DEBUG >= DLVL_DEVEL
    HIGH_MSG("Socket original = (%d / %d), copy = (%d / %d)", rhs.sSend, rhs.sRecv, sSend, sRecv);
#endif
#ifdef SSL
  }
#endif
  return *this;
}

/// Returns true if the given address can be matched with the remote host.
/// Can no longer return true after any socket error have occurred.
bool Socket::Connection::isAddress(const std::string &addr){
  return isBinAddress(rAddr.binForm(), addr);
}

bool Socket::Connection::isLocal(){
  return Socket::isLocal(rAddr.host());
}

/// Create a new base Server. The socket is never connected, and a placeholder for later
/// connections.
Socket::Server::Server(){
  sock = -1;
}// Socket::Server base Constructor

/// Create a new Server from existing socket.
Socket::Server::Server(int fromSock){
  sock = fromSock;
  if (sock >= 0) { bindAddr = getSocketName(sock); }
}

/// Create a new TCP Server. The socket is immediately bound and set to listen.
/// A maximum of 100 connections will be accepted between accept() calls.
/// Any further connections coming in will be dropped.
/// \param port The TCP port to listen on
/// \param hostname (optional) The interface to bind to. The default is 0.0.0.0 (all interfaces).
/// \param nonblock (optional) Whether accept() calls will be nonblocking. Default is false
/// (blocking).
Socket::Server::Server(int port, std::string hostname, bool nonblock){
  if (!IPv6bind(port, hostname, nonblock) && !IPv4bind(port, hostname, nonblock)){
    FAIL_MSG("Could not create socket %s:%i! Error: %s", hostname.c_str(), port, errors.c_str());
    sock = -1;
  }
}// Socket::Server TCP Constructor

/// Attempt to bind an IPv6 socket.
/// \param port The TCP port to listen on
/// \param hostname The interface to bind to. The default is 0.0.0.0 (all interfaces).
/// \param nonblock Whether accept() calls will be nonblocking. Default is false (blocking).
/// \return True if successful, false otherwise.
bool Socket::Server::IPv6bind(int port, std::string hostname, bool nonblock){
  sock = socket(AF_INET6, SOCK_STREAM, 0);
  if (sock < 0){
    errors = strerror(errno);
    ERROR_MSG("Could not create IPv6 socket %s:%i! Error: %s", hostname.c_str(), port, errors.c_str());
    return false;
  }
  int on = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#ifdef __CYGWIN__
  on = 0;
  setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
#endif
  if (nonblock){
    int flags = fcntl(sock, F_GETFL, 0);
    flags |= O_NONBLOCK;
    fcntl(sock, F_SETFL, flags);
  }
  struct sockaddr_in6 addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons(port); // set port
  // set interface, 0.0.0.0 (default) is all
  if (hostname == "0.0.0.0" || hostname.length() == 0){
    addr.sin6_addr = in6addr_any;
  }else{
    if (inet_pton(AF_INET6, hostname.c_str(), &addr.sin6_addr) != 1){
      errors = strerror(errno);
      HIGH_MSG("Could not convert '%s' to a valid IPv6 address", hostname.c_str());
      close();
      return false;
    }
  }
  int ret = bind(sock, (sockaddr *)&addr, sizeof(addr)); // do the actual bind
  if (ret == 0){
    ret = listen(sock, 500); // start listening, backlog of 500 allowed
    if (ret == 0){
      bindAddr.reserve();
      socklen_t alen = bindAddr.size();
      if (getsockname(sock, bindAddr, &alen)) { WARN_MSG("Could not read bind address: %s", strerror(errno)); }
      INFO_MSG("Socket bound to: %s", bindAddr.toString().c_str());
      return true;
    }else{
      errors = strerror(errno);
      ERROR_MSG("IPv6 listen failed! Error: %s", errors.c_str());
      close();
      return false;
    }
  }else{
    errors = strerror(errno);
    ERROR_MSG("IPv6 Binding %s:%i failed (%s)", hostname.c_str(), port, errors.c_str());
    close();
    return false;
  }
}

/// Attempt to bind an IPv4 socket.
/// \param port The TCP port to listen on
/// \param hostname The interface to bind to. The default is 0.0.0.0 (all interfaces).
/// \param nonblock Whether accept() calls will be nonblocking. Default is false (blocking).
/// \return True if successful, false otherwise.
bool Socket::Server::IPv4bind(int port, std::string hostname, bool nonblock){
  sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0){
    errors = strerror(errno);
    ERROR_MSG("Could not create IPv4 socket %s:%i! Error: %s", hostname.c_str(), port, errors.c_str());
    return false;
  }
  int on = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  if (nonblock){
    int flags = fcntl(sock, F_GETFL, 0);
    flags |= O_NONBLOCK;
    fcntl(sock, F_SETFL, flags);
  }
  struct sockaddr_in addr4;
  memset(&addr4, 0, sizeof(addr4));
  addr4.sin_family = AF_INET;
  addr4.sin_port = htons(port); // set port
  // set interface, 0.0.0.0 (default) is all
  if (hostname == "0.0.0.0" || hostname.length() == 0){
    addr4.sin_addr.s_addr = INADDR_ANY;
  }else{
    if (inet_pton(AF_INET, hostname.c_str(), &addr4.sin_addr) != 1){
      errors = strerror(errno);
      HIGH_MSG("Could not convert '%s' to a valid IPv4 address", hostname.c_str());
      close();
      return false;
    }
  }
  int ret = bind(sock, (sockaddr *)&addr4, sizeof(addr4)); // do the actual bind
  if (ret == 0){
    ret = listen(sock, 500); // start listening, backlog of 500 allowed
    if (ret == 0){
      bindAddr.reserve();
      socklen_t alen = bindAddr.size();
      if (getsockname(sock, bindAddr, &alen)) { WARN_MSG("Could not read bind address: %s", strerror(errno)); }
      INFO_MSG("Socket bound to: %s", bindAddr.toString().c_str());
      return true;
    }else{
      errors = strerror(errno);
      ERROR_MSG("IPv4 listen failed! Error: %s", errors.c_str());
      close();
      return false;
    }
  }else{
    errors = strerror(errno);
    ERROR_MSG("IPv4 Binding %s:%i failed (%s)", hostname.c_str(), port, errors.c_str());
    close();
    return false;
  }
}

/// Create a new Unix Server. The socket is immediately bound and set to listen.
/// A maximum of 100 connections will be accepted between accept() calls.
/// Any further connections coming in will be dropped.
/// The address used will first be unlinked - so it succeeds if the Unix socket already existed.
/// Watch out for this behaviour - it will delete any file located at address! \param address The
/// location of the Unix socket to bind to. \param nonblock (optional) Whether accept() calls will
/// be nonblocking. Default is false (blocking).
Socket::Server::Server(std::string address, bool nonblock){
  unlink(address.c_str());
  sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0){
    errors = strerror(errno);
    ERROR_MSG("Could not create unix socket %s! Error: %s", address.c_str(), errors.c_str());
    return;
  }
  if (nonblock){
    int flags = fcntl(sock, F_GETFL, 0);
    flags |= O_NONBLOCK;
    fcntl(sock, F_SETFL, flags);
  }
  sockaddr_un addr;
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, address.c_str(), address.size() + 1);
  int ret = bind(sock, (sockaddr *)&addr, sizeof(addr));
  if (ret == 0){
    ret = listen(sock, 500); // start listening, backlog of 500 allowed
    if (ret == 0){
      bindAddr.reserve();
      socklen_t alen = bindAddr.size();
      if (getsockname(sock, bindAddr, &alen)) { WARN_MSG("Could not read bind address: %s", strerror(errno)); }
      return;
    }else{
      errors = strerror(errno);
      ERROR_MSG("Unix listen failed! Error: %s", errors.c_str());
      close();
      return;
    }
  }else{
    errors = strerror(errno);
    ERROR_MSG("Unix Binding %s failed (%s)", address.c_str(), errors.c_str());
    close();
    return;
  }
}// Socket::Server Unix Constructor

/// Accept any waiting connections. If the Socket::Server is blocking, this function will block
/// until there is an incoming connection. If the Socket::Server is nonblocking, it might return a
/// Socket::Connection that is not connected, so check for this. \param nonblock (optional) Whether
/// the newly connected socket should be nonblocking. Default is false (blocking). \returns A
/// Socket::Connection, which may or may not be connected, depending on settings and circumstances.
Socket::Connection Socket::Server::accept(bool nonblock){
  if (sock < 0){return Socket::Connection(-1);}
  struct sockaddr_in6 tmpaddr;
  socklen_t len = sizeof(tmpaddr);
  int r = ::accept(sock, (sockaddr *)&tmpaddr, &len);
  // set the socket to be nonblocking, if requested.
  // we could do this through accept4 with a flag, but that call is non-standard...
  if (r < 0){
    if ((errno != EWOULDBLOCK) && (errno != EAGAIN) && (errno != EINTR)){
      if (errno != EINVAL){
        FAIL_MSG("Error during accept: %s. Closing server socket %d.", strerror(errno), sock);
      }
      close();
    }
    return Socket::Connection();
  }

  if (nonblock){
    int flags = fcntl(r, F_GETFL, 0);
    flags |= O_NONBLOCK;
    fcntl(r, F_SETFL, flags);
  }
  int optval = 1;
  int optlen = sizeof(optval);
  setsockopt(r, SOL_SOCKET, SO_KEEPALIVE, &optval, optlen);
  return Socket::Connection(r);
}

/// Set this socket to be blocking (true) or nonblocking (false).
void Socket::Server::setBlocking(bool blocking){
  if (sock >= 0){setFDBlocking(sock, blocking);}
}

/// Set this socket to be blocking (true) or nonblocking (false).
bool Socket::Server::isBlocking(){
  if (sock >= 0){return isFDBlocking(sock);}
  return false;
}

/// Close connection. The internal socket is closed and then set to -1.
/// If the connection is already closed, nothing happens.
/// This function calls shutdown, thus making the socket unusable in all other
/// processes as well. Do not use on shared sockets that are still in use.
void Socket::Server::close(){
  if (sock != -1){shutdown(sock, SHUT_RDWR);}
  drop();
}// Socket::Server::close

/// Close connection. The internal socket is closed and then set to -1.
/// If the connection is already closed, nothing happens.
/// This function does *not* call shutdown, allowing continued use in other
/// processes.
void Socket::Server::drop(){
  if (connected()){
    if (sock != -1){
      HIGH_MSG("ServerSocket %d closed", sock);
      errno = EINTR;
      while (::close(sock) != 0 && errno == EINTR){}
      sock = -1;
    }
  }
}// Socket::Server::drop

/// Returns the connected-state for this socket.
/// Note that this function might be slightly behind the real situation.
/// The connection status is updated after every accept attempt, when errors occur
/// and when the socket is closed manually.
/// \returns True if socket is connected, false otherwise.
bool Socket::Server::connected() const{
  return (sock >= 0);
}// Socket::Server::connected

/// Returns internal socket number.
int Socket::Server::getSocket(){
  return sock;
}

/// Create a new UDP Socket.
/// Will attempt to create an IPv6 UDP socket, on fail try a IPV4 UDP socket.
/// If both fail, prints an DLVL_FAIL debug message.
/// \param nonblock Whether the socket should be nonblocking.
Socket::UDPConnection::UDPConnection(bool nonblock){
  init(nonblock);
} // Socket::UDPConnection UDP Constructor

/// Create a new UDP socket, with local sender and/or remote destination pre-set.
/// This ensure the address family matches, but does not bind or connect.
Socket::UDPConnection::UDPConnection(const void * dest, size_t destLen, const void * loc, size_t locLen){
  // Attempt to detect socket family; default to IPv6 if undetectable
  int fam = AF_INET6;
  if (dest && destLen){fam = ((sockaddr*)dest)->sa_family;}
  if (loc && locLen){fam = ((sockaddr*)loc)->sa_family;}

  // Init with detected family
  init(false, fam);

  // Allocate buffers and fill them with the addresses
  allocateDestination(false);
  if (dest && destLen){
    destAddr.assign(dest, destLen);
    fam = ((sockaddr*)dest)->sa_family;
  }
  if (loc && locLen){
    recvAddr.assign(loc, locLen);
    fam = ((sockaddr*)loc)->sa_family;
  }
}

/// Create a new UDP socket, with local sender and/or remote destination pre-set.
/// This ensure the address family matches, but does not bind or connect.
Socket::UDPConnection::UDPConnection(const Socket::Address & remote, const Socket::Address & local) {
  // Attempt to detect socket family; default to IPv6 if undetectable
  int fam = AF_INET6;
  if (remote) { fam = remote.family(); }
  if (local) { fam = local.family(); }

  // Init with detected family
  init(false, fam);

  // Allocate buffers and fill them with the addresses
  allocateDestination(false);
  if (remote) {
    destAddr.assign(remote, remote.size());
    fam = remote.family();
  }
  if (local) {
    recvAddr.assign(local, local.size());
    fam = local.family();
  }
}

void Socket::UDPConnection::init(bool _nonblock, int _family){
#if defined(_WIN32) // || defined(__CYGWIN__)
  if (!WS_STARTED) WSADATA wsd;
  err = WSAStartup(0x0202, &wsd);
  if (err)
    FAIL_MSG("Could not create Windows UDP socket: %s", strerror(errno));
  else if (LOBYTE(wsaData.wVersion) != 2 || HIBYTE(wsaData.wVersion) != 2) {
    WSACleanup();
    FAIL_MSG("Version mismatch for WinSock DLL: %s", strerror(errno));
  }
  WS_STARTED = true;
#endif

  lastPace = 0;
  family = _family;
  hasDTLS = false;
  isConnected = false;
  wasEncrypted = false;
  pretendReceive = false;
  ignoreSendErrors = false;
  intTimer = 0;
  finTimer = 0;
  sock = socket(family, SOCK_DGRAM, 0);
  if (sock == -1 && family == AF_INET6){
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    family = AF_INET;
  }
  if (sock == -1){
    FAIL_MSG("Could not create UDP socket: %s", strerror(errno));
  }else{
    isBlocking = !_nonblock;
    if (_nonblock){setBlocking(!_nonblock);}
    checkRecvBuf();
  }

  {
    // Allow address re-use
    int on = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  }

  up = 0;
  down = 0;
  hasReceiveData = false;
#ifdef __CYGWIN__
  data.allocate(SOCKETSIZE);
#else
  data.allocate(2048);
#endif
}

void Socket::UDPConnection::assimilate(int _sock){
  if (sock != -1){close();}
  sock = _sock;
  { // Extract socket family
    bindAddr.reserve();
    socklen_t alen = bindAddr.size();
    getsockname(sock, bindAddr, &alen);
  }
}

#if HAVE_UPSTREAM_MBEDTLS_SRTP
#if MBEDTLS_VERSION_MAJOR > 2
static void dtlsExtractKeyData( void *user, mbedtls_ssl_key_export_type type, const unsigned char *ms, size_t, const unsigned char client_random[32], const unsigned char server_random[32], mbedtls_tls_prf_types tls_prf_type){
#else
static int dtlsExtractKeyData( void *user, const unsigned char *ms, const unsigned char *, size_t, size_t, size_t, const unsigned char client_random[32], const unsigned char server_random[32], mbedtls_tls_prf_types tls_prf_type){
#endif
  Socket::UDPConnection *udpSock = static_cast<Socket::UDPConnection *>(user);
  memcpy(udpSock->master_secret, ms, sizeof(udpSock->master_secret));
  memcpy(udpSock->randbytes, client_random, 32);
  memcpy(udpSock->randbytes + 32, server_random, 32);
  udpSock->tls_prf_type = tls_prf_type;

  if (getenv("SSLKEYLOGFILE")){
#if MBEDTLS_VERSION_MAJOR > 2
    dumpSecrets(user, type, ms, 0, client_random, server_random, tls_prf_type);
#else
    dumpSecrets(user, ms, 0, 0, 0, 0, client_random, server_random, tls_prf_type);
#endif
  }
#if MBEDTLS_VERSION_MAJOR == 2
  return 0;
#endif
}
#endif

#ifdef SSL
void Socket::UDPConnection::initDTLS(mbedtls_x509_crt *cert, mbedtls_pk_context *key, bool asClient) {
  hasDTLS = true;
  nextDTLSRead.clear();

  int r = 0;
  char mbedtls_msg[1024];

  // Null out the contexts before use
  memset((void *)&entropy_ctx, 0x00, sizeof(entropy_ctx));
  memset((void *)&rand_ctx, 0x00, sizeof(rand_ctx));
  memset((void *)&ssl_ctx, 0x00, sizeof(ssl_ctx));
  memset((void *)&ssl_conf, 0x00, sizeof(ssl_conf));
  memset((void *)&cookie_ctx, 0x00, sizeof(cookie_ctx));
  memset((void *)&timer_ctx, 0x00, sizeof(timer_ctx));
  // Initialize contexts
  mbedtls_entropy_init(&entropy_ctx);
  mbedtls_ctr_drbg_init(&rand_ctx);
  mbedtls_ssl_init(&ssl_ctx);
  mbedtls_ssl_config_init(&ssl_conf);
  mbedtls_ssl_cookie_init(&cookie_ctx);

  /* seed and setup the random number generator */
  r = mbedtls_ctr_drbg_seed(&rand_ctx, mbedtls_entropy_func, &entropy_ctx, (const unsigned char *)"mist-srtp", 9);
  if (r){
    mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
    FAIL_MSG("dTLS could not init drbg seed: %s", mbedtls_msg);
    return;
  }

  /* load defaults into our ssl_conf */
  int endpoint = asClient ? MBEDTLS_SSL_IS_CLIENT : MBEDTLS_SSL_IS_SERVER;
  r = mbedtls_ssl_config_defaults(&ssl_conf, endpoint, MBEDTLS_SSL_TRANSPORT_DATAGRAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (r){
    mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
    FAIL_MSG("dTLS could not set defaults: %s", mbedtls_msg);
    return;
  }

  mbedtls_ssl_conf_authmode(&ssl_conf, MBEDTLS_SSL_VERIFY_NONE);
  mbedtls_ssl_conf_rng(&ssl_conf, mbedtls_ctr_drbg_random, &rand_ctx);
  mbedtls_ssl_conf_ca_chain(&ssl_conf, cert, NULL);
  mbedtls_ssl_conf_cert_profile(&ssl_conf, &mbedtls_x509_crt_profile_default);

  // Uncomment to force dTLS 1.2 - browsers set this to the default, though
  // mbedtls_ssl_conf_min_version(&ssl_conf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);

  // Debug message printing
  // mbedtls_ssl_conf_dbg(&ssl_conf, print_mbedtls_debug_message, stdout);
  // mbedtls_debug_set_threshold(10);

  // enable SRTP support (non-fatal on error)
#if !HAVE_UPSTREAM_MBEDTLS_SRTP
  mbedtls_ssl_srtp_profile srtpPro[] ={MBEDTLS_SRTP_AES128_CM_HMAC_SHA1_80, MBEDTLS_SRTP_AES128_CM_HMAC_SHA1_32};
  r = mbedtls_ssl_conf_dtls_srtp_protection_profiles(&ssl_conf, srtpPro, sizeof(srtpPro) / sizeof(srtpPro[0]));
#else
  static mbedtls_ssl_srtp_profile srtpPro[] ={MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80, MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_32, MBEDTLS_TLS_SRTP_UNSET};
  r = mbedtls_ssl_conf_dtls_srtp_protection_profiles(&ssl_conf, srtpPro);
#endif
  if (r){
    mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
    WARN_MSG("dTLS could not set SRTP profiles: %s", mbedtls_msg);
  }

#if HAVE_UPSTREAM_MBEDTLS_SRTP && MBEDTLS_VERSION_MAJOR == 2
  mbedtls_ssl_conf_export_keys_ext_cb(&ssl_conf, dtlsExtractKeyData, this);
#endif

  /* cert certificate chain + key, so we can verify the client-hello signed data */
  r = mbedtls_ssl_conf_own_cert(&ssl_conf, cert, key);
  if (r){
    mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
    FAIL_MSG("dTLS could not set certificate: %s", mbedtls_msg);
    return;
  }

  if (!asClient) {
    // cookie setup (to prevent ddos, server-only)
    r = mbedtls_ssl_cookie_setup(&cookie_ctx, mbedtls_ctr_drbg_random, &rand_ctx);
    if (r) {
      mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
      FAIL_MSG("dTLS could not set SSL cookie: %s", mbedtls_msg);
      return;
    }
    mbedtls_ssl_conf_dtls_cookies(&ssl_conf, mbedtls_ssl_cookie_write, mbedtls_ssl_cookie_check, &cookie_ctx);
  } else {
    mbedtls_ssl_conf_handshake_timeout(&ssl_conf, 100, 1000);
    // Limit to less ciphersuites? Doesn't seem to matter.
    // mbedtls_ssl_conf_ciphersuites(&ssl_conf, suites);
    mbedtls_ssl_conf_session_tickets(&ssl_conf, MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
  }

  // setup the ssl context
  r = mbedtls_ssl_setup(&ssl_ctx, &ssl_conf);
  if (r){
    mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
    FAIL_MSG("dTLS could not setup: %s", mbedtls_msg);
    return;
  }

#if MBEDTLS_VERSION_MAJOR > 2
  mbedtls_ssl_set_export_keys_cb(&ssl_ctx, dtlsExtractKeyData, this);
#endif

  // set input/output callbacks
  mbedtls_ssl_set_bio(&ssl_ctx, (void *)this, [](void *s, const unsigned char *buf, size_t len) {
    return ((Socket::UDPConnection *)s)->dTLSWrite(buf, len);
  }, [](void *s, unsigned char *buf, size_t len) { return ((Socket::UDPConnection *)s)->dTLSRead(buf, len); }, NULL);

  mbedtls_ssl_set_timer_cb(&ssl_ctx, this, [](void *p, uint32_t int_ms, uint32_t fin_ms) {
    Socket::UDPConnection & u = *((Socket::UDPConnection *)p);
    uint64_t bms = Util::bootMS();
    u.intTimer = int_ms ? bms + int_ms : 0;
    u.finTimer = fin_ms ? bms + fin_ms : 0;
  }, [](void *p) {
    Socket::UDPConnection & u = *((Socket::UDPConnection *)p);
    uint64_t bms = Util::bootMS();
    if (!u.finTimer) { return -1; }
    int passed = 0;
    if (u.intTimer <= bms) { ++passed; }
    if (u.finTimer <= bms) { ++passed; }
    return passed;
  });

  if (asClient) {
    handshake();
  } else {
    // set transport ID (non-fatal on error)
    r = mbedtls_ssl_set_client_transport_id(&ssl_ctx, (const unsigned char *)"mist", 4);
    if (r) {
      mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
      WARN_MSG("dTLS could not set transport ID: %s", mbedtls_msg);
    }
  }
}

void Socket::UDPConnection::handshake() {
  char mbedtls_msg[1024];
  int ret = mbedtls_ssl_handshake(&ssl_ctx);
  mbedtls_strerror(ret, mbedtls_msg, sizeof(mbedtls_msg));
}

bool Socket::UDPConnection::handshakeComplete(){
#if MBEDTLS_VERSION_MAJOR > 2
    return mbedtls_ssl_is_handshake_over(&ssl_ctx);
#else
    return (ssl_ctx.state == MBEDTLS_SSL_HANDSHAKE_OVER);
#endif
}

void Socket::UDPConnection::deinitDTLS(){
  if (hasDTLS){
    mbedtls_entropy_free(&entropy_ctx);
    mbedtls_ctr_drbg_free(&rand_ctx);
    mbedtls_ssl_free(&ssl_ctx);
    mbedtls_ssl_config_free(&ssl_conf);
    mbedtls_ssl_cookie_free(&cookie_ctx);
    hasDTLS = true;
  }
}

int Socket::UDPConnection::dTLSRead(unsigned char *buf, size_t _len){
  if (!nextDTLSRead.size()){return MBEDTLS_ERR_SSL_WANT_READ;}
  size_t len = _len;
  if (len > nextDTLSRead.front().size()){len = nextDTLSRead.front().size();}
  memcpy(buf, nextDTLSRead.front(), len);
  nextDTLSRead.pop_front();
  return len;
}

int Socket::UDPConnection::dTLSWrite(const unsigned char *buf, size_t len){
  sendPaced((const char *)buf, len, false);
  return len;
}

void Socket::UDPConnection::dTLSReset(){
  char mbedtls_msg[1024];
  int r = mbedtls_ssl_session_reset(&ssl_ctx);
  if (r){
    mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
    FAIL_MSG("dTLS could not reset session: %s", mbedtls_msg);
    return;
  }

  // set transport ID (non-fatal on error)
  r = mbedtls_ssl_set_client_transport_id(&ssl_ctx, (const unsigned char *)"mist", 4);
  if (r){
    mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
    WARN_MSG("dTLS could not set transport ID: %s", mbedtls_msg);
  }
}
#endif //if SSL

///Checks if the UDP receive buffer is at least 1 mbyte, attempts to increase and warns user through log message on failure.
void Socket::UDPConnection::checkRecvBuf(){
  if (sock == -1){return;}
  int recvbuf = 0;
  int origbuf = 0;
  socklen_t slen = sizeof(recvbuf);
  getsockopt(sock, SOL_SOCKET, SO_RCVBUF, (void*)&recvbuf, &slen);
  origbuf = recvbuf;
  if (recvbuf < 1024*1024){
    recvbuf = 1024*1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (void*)&recvbuf, sizeof(recvbuf));
    slen = sizeof(recvbuf);
    getsockopt(sock, SOL_SOCKET, SO_RCVBUF, (void*)&recvbuf, &slen);
#ifdef __linux__
#ifndef __CYGWIN__
    if (recvbuf < 1024*1024){
      recvbuf = 1024*1024;
      setsockopt(sock, SOL_SOCKET, SO_RCVBUFFORCE, (void*)&recvbuf, sizeof(recvbuf));
      slen = sizeof(recvbuf);
      getsockopt(sock, SOL_SOCKET, SO_RCVBUF, (void*)&recvbuf, &slen);
    }
#endif
#endif
    if (recvbuf < 200*1024){
      recvbuf = 200*1024;
      setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (void*)&recvbuf, sizeof(recvbuf));
      slen = sizeof(recvbuf);
      getsockopt(sock, SOL_SOCKET, SO_RCVBUF, (void*)&recvbuf, &slen);
#ifdef __linux__
#ifndef __CYGWIN__
      if (recvbuf < 200*1024){
        recvbuf = 200*1024;
        setsockopt(sock, SOL_SOCKET, SO_RCVBUFFORCE, (void*)&recvbuf, sizeof(recvbuf));
        slen = sizeof(recvbuf);
        getsockopt(sock, SOL_SOCKET, SO_RCVBUF, (void*)&recvbuf, &slen);
      }
#endif
#endif
    }
    if (recvbuf < 200*1024){
      WARN_MSG("Your UDP receive buffer is set < 200 kbyte (%db) and the kernel denied our request for an increase. It's recommended to set your net.core.rmem_max setting to at least 200 kbyte for best results.", origbuf);
    }
  }
}

/// Copies a UDP socket, re-allocating local copies of any needed structures.
/// The data/data_size/data_len variables are *not* copied over.
Socket::UDPConnection::UDPConnection(const UDPConnection &o){
  init(!o.isBlocking, o.family);
  INFO_MSG("Copied socket of type %s", addrFam(o.family));
  if (o.destAddr.size()){destAddr = o.destAddr;}
  if (o.recvAddr.size()){recvAddr = o.recvAddr;}
  autoSwitch = o.autoSwitch;
  if (o.data.size()){
    data = o.data;
    pretendReceive = true;
  }
  hasReceiveData = o.hasReceiveData;
}

/// Close the UDP socket
void Socket::UDPConnection::close(){
  if (sock != -1){
    errno = EINTR;
    while (::close(sock) != 0 && errno == EINTR){}
    sock = -1;
  }
}

/// Set the UDP socket to -1 so that close does not close the socket
void Socket::UDPConnection::drop() {
  sock = -1;
}

/// Closes the UDP socket, cleans up any memory allocated by the socket.
Socket::UDPConnection::~UDPConnection(){
  close();
#ifdef SSL
  deinitDTLS();
#endif
}


bool Socket::UDPConnection::operator==(const Socket::UDPConnection& b) const{
  // UDP sockets are equal if they refer to the same underlying socket or are both closed
  if (sock == b.sock){return true;}
  // If either is closed (and the other is not), not equal.
  if (sock == -1 || b.sock == -1){return false;}
  // They are inequal if they hold differing local or remote address.
  if (recvAddr.size() != b.recvAddr.size()) { return false; }
  if (destAddr.size() != b.destAddr.size()) { return false; }
  if (memcmp(recvAddr, b.recvAddr, recvAddr.size())) { return false; }
  if (memcmp(destAddr, b.destAddr, destAddr.size())) { return false; }
  // Same local and remote address! They are equal.
  return true;
}

bool Socket::UDPConnection::equals(const Socket::Address & remote, const Socket::Address & local) const {
  return Socket::Address(recvAddr) == local && Socket::Address(destAddr) == remote;
}

Socket::UDPConnection::operator bool() const{return sock != -1;}

// Sets socket family type (to IPV4 or IPV6) (AF_INET=2, AF_INET6=10)
void Socket::UDPConnection::setSocketFamily(int AF_TYPE) {
  HIGH_MSG("Switching UDP socket from %s to %s", addrFam(family), addrFam(AF_TYPE));
  family = AF_TYPE;
}

/// Allocates enough space for the largest type of address we support, so that receive calls can write to it.
void Socket::UDPConnection::allocateDestination(bool setPktInfo) {
  destAddr.reserve();
  recvAddr.reserve();
#ifdef HASPKTINFO
  if (!setPktInfo) return;
  const int opt = 1;
  if (setsockopt(sock, IPPROTO_IP, IP_PKTINFO, &opt, sizeof(opt))){
    if (family != AF_INET6){WARN_MSG("Could not set IPv4 packet info receiving enabled!");}
  }
  if (family == AF_INET6){
    if (setsockopt(sock, IPPROTO_IPV6, G_IPV6_PKTINFO, &opt, sizeof(opt))) {
      WARN_MSG("Could not set IPv6 packet info receiving enabled!");
    }
  }
#endif
}

/// Sets remote/local address for connect() call.
/// Either may be zero pointer or zero length, which will simply not change it from the current address (if any).
/// Guarantees both addresses are allocated, will be initialized to all zeroes if not allocated yet.
void Socket::UDPConnection::setAddresses(void * dest, size_t destLen, void * loc, size_t locLen){
  allocateDestination(false);
  if (dest && destLen){destAddr.assign(dest, destLen);}
  if (loc && locLen) { recvAddr.assign(loc, locLen); }

  // If the local address changed, we may have to guess the recvInterface as well
  if (loc && locLen) {
    // Loopback or own-address destinations: let the OS pick the interface
    if (destAddr.isLoopback() || destAddr.host() == recvAddr.host()) {
      recvInterface = 0;
      return;
    }

#ifdef __CYGWIN__
    // Calling getifaddrs() is slow on Windows, so cache lookups for a few seconds
    static std::map<std::string, std::pair<int, uint64_t>> ifCache;
    const std::string ifKey = recvAddr.host();
    const uint64_t now = Util::bootMS();
    auto cached = ifCache.find(ifKey);
    if (cached != ifCache.end() && now - cached->second.second < 5000) {
      recvInterface = cached->second.first;
      return;
    }
    if (ifCache.size() > 256) { ifCache.clear(); }
#endif

    bool found = false;
    struct ifaddrs *ifaddr;
    if (getifaddrs(&ifaddr)) { return; }
    std::string recvBin = recvAddr.binForm();

    // First we try and find the interface which matches the exact location address
    for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
      if (ifa->ifa_addr == NULL) continue;
      if (ifa->ifa_addr->sa_family != AF_INET && ifa->ifa_addr->sa_family != AF_INET6) continue;
      if (recvBin == Socket::Address(ifa->ifa_addr).binForm()) {
        recvInterface = if_nametoindex(ifa->ifa_name);
        found = true;
        break;
      }
    }

    // Otherwise we will try and find the first interface with an address on the same subnet
    if (!found) {
      for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_netmask == NULL) continue;
        if (ifa->ifa_addr->sa_family != AF_INET && ifa->ifa_addr->sa_family != AF_INET6) continue;
        if (ifa->ifa_netmask->sa_family != ifa->ifa_addr->sa_family) continue;
        uint8_t checkBits = 0;
        if (ifa->ifa_addr->sa_family == AF_INET) {
          checkBits = 96 + std::bitset<32>(*(uint32_t *)Socket::Address(ifa->ifa_netmask).ipPtr()).count();
        }
        if (ifa->ifa_addr->sa_family == AF_INET6) {
          Socket::Address mask(ifa->ifa_netmask);
          uint32_t *ptr = (uint32_t *)Socket::Address(ifa->ifa_netmask).ipPtr();
          checkBits = std::bitset<32>(ptr[0]).count() + std::bitset<32>(ptr[1]).count() +
            std::bitset<32>(ptr[2]).count() + std::bitset<32>(ptr[3]).count();
        }
        if (matchIPv6Addr(recvBin, Socket::Address(ifa->ifa_addr).binForm(), checkBits)) {
          recvInterface = if_nametoindex(ifa->ifa_name);
          found = true;
          break;
        }
      }
    }
    freeifaddrs(ifaddr);

    // No match: don't reuse a stale interface index
    if (!found) { recvInterface = 0; }
#ifdef __CYGWIN__
    ifCache[ifKey] = {recvInterface, now};
#endif
  }
}

/// Stores the properties of the receiving end of this UDP socket.
/// This will be the receiving end for all SendNow calls.
void Socket::UDPConnection::SetDestination(std::string destIp, uint32_t port){
  DONTEVEN_MSG("Setting destination to %s:%u", destIp.c_str(), port);

  std::deque<Socket::Address> addrs = getAddrs(destIp, port, family);
  for (auto & it : addrs) {
    if (setDestination(it)) { return; }
  }
  destAddr.clear();
  allocateDestination();
  FAIL_MSG("Could not set destination for UDP socket: %s:%d", destIp.c_str(), port);
}// Socket::UDPConnection SetDestination

bool Socket::UDPConnection::setDestination(const sockaddr *addr, const size_t size) {
  return setDestination(Socket::Address(addr, size));
}

bool Socket::UDPConnection::setDestination(const Socket::Address & addr) {
  // UDP sockets can on-the-fly switch between IPv4/IPv6 if necessary
  if (family != addr.family()) {
    if (ignoreSendErrors){return false;}
    // Leaving an unspecified family is expected, only a switch between real families is notable
    DEBUG_MSG(family == AF_UNSPEC ? DLVL_HIGH : DLVL_WARN, "Switching UDP socket from %s to %s", addrFam(family),
              addrFam(addr.family()));
    close();
    family = addr.family();
    sock = socket(family, SOCK_DGRAM, 0);
    {
      // Allow address re-use
      int on = 1;
      setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    }
    if (family == AF_INET6){
      const int optval = 0;
      if (setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, &optval, sizeof(optval)) < 0){
        WARN_MSG("Could not set IPv6 UDP socket to be dual-stack! %s", strerror(errno));
      }
    }
    checkRecvBuf();
    if (bindAddr) {
      INFO_MSG("Rebinding to %s %s", bindAddr.toString().c_str(), boundMulti.c_str());
      bind(bindAddr, boundMulti);
    }
  }
  hasReceiveData = false;
  destAddr = addr;
  HIGH_MSG("Set UDP destination to %s", destAddr.toString().c_str());
  return true;
}

const Socket::Address & Socket::UDPConnection::getRemoteAddr() const {
  return destAddr;
}

const Socket::Address & Socket::UDPConnection::getLocalAddr() const {
  return recvAddr;
}

const Socket::Address & Socket::UDPConnection::getBoundAddr() const {
  return bindAddr;
}

/// Sets the socket to be blocking if the parameters is true.
/// Sets the socket to be non-blocking otherwise.
void Socket::UDPConnection::setBlocking(bool blocking){
  if (sock >= 0){
    setFDBlocking(sock, blocking);
    isBlocking = blocking;
  }
}

void Socket::UDPConnection::setIgnoreSendErrors(bool ign){
  ignoreSendErrors = ign;
}

/// Sends a UDP datagram using the buffer sdata.
/// This function simply calls SendNow(const char*, size_t)
void Socket::UDPConnection::SendNow(const std::string &sdata){
  SendNow(sdata.c_str(), sdata.size());
}

/// Sends a UDP datagram using the buffer sdata.
/// sdata is required to be NULL-terminated.
/// This function simply calls SendNow(const char*, size_t)
void Socket::UDPConnection::SendNow(const char *sdata){
  int len = strlen(sdata);
  SendNow(sdata, len);
}

/// Sends a UDP datagram using the buffer sdata of length len.
/// Does not do anything if len < 1.
/// Prints an DLVL_FAIL level debug message if sending failed.
void Socket::UDPConnection::SendNow(const char *sdata, size_t len){
  SendNow(sdata, len, destAddr, destAddr.size());
}

/// Sends a UDP datagram using the buffer sdata of length len.
/// Does not do anything if len < 1.
/// Prints an DLVL_FAIL level debug message if sending failed.
void Socket::UDPConnection::SendNow(const char *sdata, size_t len, sockaddr * dAddr, size_t dAddrLen){
  if (len < 1 || sock == -1){return;}
  if (isConnected){
    int r = send(sock, sdata, len, 0);
    if (r > 0){
      up += r;
    }else{
      if (ignoreSendErrors){return;}
      if (errno == EDESTADDRREQ){
        close();
        return;
      }
#if defined(ENOKEY)
      if (errno == ENOKEY) {
        close();
        return;
      }
#endif
      FAIL_MSG("Could not send UDP data through %d: %s", sock, strerror(errno));
    }
    return;
  }
#ifdef HASPKTINFO
  if (hasReceiveData && recvAddr.size()) {
    char msg_control[0x100];

#if defined(_WIN32) && !defined(__CYGWIN__)
    WSABUF wsa_iovec, wsa_control;
    wsa_iovec.len = len;
    wsa_iovec.buf = (void *)sdata;
    wsa_control.buf = msg_control;
    wsa_control.len = sizeof(msg_control);
    WSAMSG wsa_msg;
    wsa_msg.name = dAddr;
    wsa_msg.namelen = dAddrLen;
    wsa_msg.lpBuffers = &wsa_iovec;
    wsa_msg.dwBufferCount = 1;
    wsa_msg.dwFlags = 0;

#else // non-windows systems
    iovec iovec;
    iovec.iov_base = (void*)sdata;
    iovec.iov_len = len;
    msghdr mHdr;
    mHdr.msg_control = msg_control;
    mHdr.msg_controllen = sizeof(msg_control);
    mHdr.msg_name = dAddr;
    mHdr.msg_namelen = dAddrLen;
    mHdr.msg_iov = &iovec;
    mHdr.msg_iovlen = 1;
    mHdr.msg_flags = 0;
#endif

    int cmsg_space = 0;
    CMSGHDR *cmsg = CMSG_FIRSTHDR(&mHdr);
    bool v4PktInfo = family == AF_INET;
#if defined(_WIN32) || defined(__CYGWIN__)
    // Winsock needs IPv4 pktinfo when a dual-stack socket sends to an IPv4-mapped address
    bool v4Mapped = family == AF_INET6 && dAddr->sa_family == AF_INET6 && recvAddr.is4in6() &&
      IN6_IS_ADDR_V4MAPPED(&((sockaddr_in6 *)dAddr)->sin6_addr);
    if (v4Mapped) { v4PktInfo = true; }
#endif
    if (v4PktInfo) {
      cmsg->cmsg_level = IPPROTO_IP;
      cmsg->cmsg_type = IP_PKTINFO;

      struct in_pktinfo in_pktinfo;
#if defined(_WIN32) || defined(__CYGWIN__)
      memcpy(&(in_pktinfo.ipi_addr), recvAddr.ipPtr() + (v4Mapped ? 12 : 0), sizeof(in_pktinfo.ipi_addr));
#else
      memcpy(&(in_pktinfo.ipi_spec_dst), recvAddr.ipPtr(), sizeof(in_pktinfo.ipi_spec_dst));
#endif
      in_pktinfo.ipi_ifindex = recvInterface;
      cmsg->cmsg_len = CMSG_LEN(sizeof(in_pktinfo));
      *(struct in_pktinfo*)CMSG_DATA(cmsg) = in_pktinfo;
      cmsg_space += CMSG_SPACE(sizeof(in_pktinfo));
    } else if (family == AF_INET6) {
      cmsg->cmsg_level = IPPROTO_IPV6;
      cmsg->cmsg_type = IPV6_PKTINFO;

      struct in6_pktinfo in6_pktinfo;
      memcpy(&(in6_pktinfo.ipi6_addr), recvAddr.ipPtr(), sizeof(in6_pktinfo.ipi6_addr));
      in6_pktinfo.ipi6_ifindex = recvInterface;
      cmsg->cmsg_len = CMSG_LEN(sizeof(in6_pktinfo));
      *(struct in6_pktinfo*)CMSG_DATA(cmsg) = in6_pktinfo;
      cmsg_space += CMSG_SPACE(sizeof(in6_pktinfo));
    }

#if defined(_WIN32) && !defined(__CYGWIN__)
    wsa_control.len = c_msg_space;
    int nBytes = 0;
    int res = WSASendMsg(sock, &wsa_msg, 0, &nBytes, NULL, NULL);
    if (res != SOCKET_ERROR) {
      up += nBytes;
    } else {
      if (errno != ENETUNREACH && !ignoreSendErrors) {
        FAIL_MSG("Could not send UDP data through %d: %s", sock, strerror(errno));
      }
    }
#else // non-windows systems
    mHdr.msg_controllen = cmsg_space;
    int nBytes = sendmsg(sock, &mHdr, 0);
    if (nBytes > 0) {
      up += nBytes;
    } else {
      if (errno != ENETUNREACH && !ignoreSendErrors){
        FAIL_MSG("Could not send UDP data through %d: %s (%d)", sock, strerror(errno), errno);
      }
    }
#endif
    return;
  } else {
#endif
    int nBytes = sendto(sock, sdata, len, 0, dAddr, dAddrLen);
    if (nBytes > 0) {
      up += nBytes;
    } else {
      if (errno != ENETUNREACH && !ignoreSendErrors){
        FAIL_MSG("Could not send UDP data through %d: %s", sock, strerror(errno));
      }
    }
#ifdef HASPKTINFO
  }
#endif
}

/// Queues sdata, len for sending over this socket.
/// If there has been enough time since the last packet, sends immediately.
/// Warning: never call sendPaced for the same socket from a different thread!
/// Note: Only actually encrypts if initDTLS was called in the past.
void Socket::UDPConnection::sendPaced(const char *sdata, size_t len, bool encrypt){
#ifdef SSL 
  if (hasDTLS && encrypt){
    if (!handshakeComplete()){
      WARN_MSG("Attempting to write encrypted data before handshake completed! Data was thrown away.");
      return;
    }
    int write = mbedtls_ssl_write(&ssl_ctx, (unsigned char*)sdata, len);
    if (write <= 0){WARN_MSG("Could not write DTLS packet!");}
  }else{
#endif
    if (!paceQueue.size() && (!lastPace || Util::getMicros(lastPace) > 10000)){
      SendNow(sdata, len);
      lastPace = Util::getMicros();
    }else{
      paceQueue.push_back(Util::ResizeablePointer());
      paceQueue.back().assign(sdata, len);
      // Try to send a packet, if time allows
      //sendPaced(0);
    }
#ifdef SSL
  }
#endif
}

// Gets time in microseconds until next sendPaced call would send something
size_t Socket::UDPConnection::timeToNextPace(uint64_t uTime){
  size_t qSize = paceQueue.size();
  if (!qSize){return std::string::npos;} // No queue? No time. Return highest possible value.
  if (!uTime){uTime = Util::getMicros();}
  uint64_t paceWait = uTime - lastPace; // Time we've waited so far already

  // Target clearing the queue in 25ms at most.
  uint64_t targetTime = 25000 / qSize;
  // If this slows us to below 1 packet per 5ms, go that speed instead.
  if (targetTime > 5000){targetTime = 5000;}
  // If the wait is over, send now.
  if (paceWait >= targetTime){return 0;}
  // Return remaining wait time
  return targetTime - paceWait;
}

/// Spends uSendWindow microseconds either sending paced packets or sleeping, whichever is more appropriate
/// Warning: never call sendPaced for the same socket from a different thread!
void Socket::UDPConnection::sendPaced(uint64_t uSendWindow){
  uint64_t currPace = Util::getMicros();
  uint64_t uTime = currPace;
  do{
    uint64_t sleepTime = uSendWindow - (uTime - currPace);
    uint64_t nextPace = timeToNextPace(uTime);
    if (sleepTime > nextPace){sleepTime = nextPace;}

    // Not sleeping? Send now!
    if (!sleepTime){
      SendNow(*paceQueue.begin(), paceQueue.begin()->size());
      paceQueue.pop_front();
      lastPace = uTime;
      continue;
    }

    {
      // Use select to wait until a packet arrives or until the next packet should be sent
      fd_set rfds;
      struct timeval T;
      T.tv_sec = sleepTime / 1000000;
      T.tv_usec = sleepTime % 1000000;
      // Watch configured FD's for input
      FD_ZERO(&rfds);
      int maxFD = getSock();
      FD_SET(maxFD, &rfds);
      int r = select(maxFD + 1, &rfds, NULL, NULL, &T);
      // If we can read the socket, immediately return and stop waiting
      if (r > 0){return;}
    }
    uTime = Util::getMicros();
  }while(uTime - currPace < uSendWindow);
}

/// Bind to a port number, returning the bound port.
/// If that fails, returns zero.
/// \arg port Port to bind to, required.
/// \arg iface Interface address to listen for packets on (may be multicast address)
/// \arg multicastInterfaces Comma-separated list of interfaces to listen on for multicast packets.
/// Optional, left out means automatically chosen by kernel. \return Actually bound port number, or
/// zero on error.
uint16_t Socket::UDPConnection::bind(int port, std::string iface, const std::string &multicastInterfaces){
  close(); // we open a new socket for each attempt
  int addr_ret;
  bool multicast = false;
  bool repeatWithIPv4 = false;
  struct addrinfo hints, *addr_result, *rp;
  memset(&hints, 0, sizeof(hints));
  hints.ai_flags = AI_ADDRCONFIG | AI_PASSIVE | AI_V4MAPPED;
  if (destAddr.size()){
    hints.ai_family = destAddr.family();
  }else{
    hints.ai_family = AF_INET6;
    repeatWithIPv4 = true;
  }

  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_protocol = IPPROTO_UDP;

  std::stringstream ss;
  ss << port;

repeatAddressFinding:

  if (iface == "0.0.0.0" || iface.length() == 0){
    if ((addr_ret = getaddrinfo(0, ss.str().c_str(), &hints, &addr_result)) != 0){
      FAIL_MSG("Could not resolve %s for UDP: %s", iface.c_str(), gai_strmagic(addr_ret));
      if (repeatWithIPv4 && hints.ai_family != AF_INET){
        hints.ai_family = AF_INET;
        goto repeatAddressFinding;
      }
      return 0;
    }
  }else{
    if ((addr_ret = getaddrinfo(iface.c_str(), ss.str().c_str(), &hints, &addr_result)) != 0){
      FAIL_MSG("Could not resolve %s for UDP: %s", iface.c_str(), gai_strmagic(addr_ret));
      if (repeatWithIPv4 && hints.ai_family != AF_INET){
        hints.ai_family = AF_INET;
        goto repeatAddressFinding;
      }
      return 0;
    }
  }

  std::string err_str;
  for (rp = addr_result; rp != NULL; rp = rp->ai_next){
    sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (sock == -1){continue;}
    {
      // Allow address re-use
      int on = 1;
      setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    }
    if (rp->ai_family == AF_INET6){
      const int optval = 0;
      if (setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, &optval, sizeof(optval)) < 0){
        WARN_MSG("Could not set IPv6 UDP socket to be dual-stack! %s", strerror(errno));
      }
    }
    checkRecvBuf();
    Socket::Address A(rp->ai_addr);
    MEDIUM_MSG("Attempting bind to %s", A.toString().c_str());
    family = rp->ai_family;
    hints.ai_family = family;
    if (family == AF_INET6){
      sockaddr_in6 *addr6 = (sockaddr_in6 *)(rp->ai_addr);
      if (memcmp((char *)&(addr6->sin6_addr), "\000\000\000\000\000\000\000\000\000\000\377\377", 12) == 0){
        // IPv6-mapped IPv4 address - 13th byte ([12]) holds the first IPv4 byte
        multicast = (((char *)&(addr6->sin6_addr))[12] & 0xF0) == 0xE0;
        // IPv4 multicast on a IPv6 socket? Abort this attempt - we should use the IPv4 native one later instead.
        if (multicast){
          close();
          continue;
        }
      }else{
        //"normal" IPv6 address - prefix ff00::/8
        multicast = (((uint8_t *)&(addr6->sin6_addr))[0] == 0xFF);
      }
    }else{
      sockaddr_in *addr4 = (sockaddr_in *)(rp->ai_addr);
      // multicast has a "1110" bit prefix
      multicast = (((char *)&(addr4->sin_addr))[0] & 0xF0) == 0xE0;
#ifdef __CYGWIN__
      // winsock cannot bind multicast; use loopback interface if we can, otherwise default to any
      if (multicast) {
        in_addr bindIp;
        if (inet_pton(AF_INET, multicastInterfaces.c_str(), &bindIp) != 1 || (ntohl(bindIp.s_addr) >> 24) != 127) {
          bindIp.s_addr = htonl(INADDR_ANY);
        }
        addr4->sin_addr = bindIp;
      }
#endif
    }
    if (multicast){
      const int optval = 1;
      if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval)) < 0){
        WARN_MSG("Could not set multicast UDP socket re-use! %s", strerror(errno));
      }
    }
    if (::bind(sock, rp->ai_addr, rp->ai_addrlen) == 0){
      bindAddr.reserve();
      socklen_t alen = bindAddr.size();
      if (getsockname(sock, bindAddr, &alen)) { WARN_MSG("Could not read bind address: %s", strerror(errno)); }
      boundMulti = multicastInterfaces;
      INFO_MSG("UDP bind success %d on %s", sock, bindAddr.toString().c_str());
      break;
    }
    if (err_str.size()){err_str += ", ";}
    err_str += A.toString() + ": " + strerror(errno);
    close(); // we open a new socket for each attempt
  }
  freeaddrinfo(addr_result);
  if (sock == -1){
    if (repeatWithIPv4 && hints.ai_family != AF_INET){
      hints.ai_family = AF_INET;
      goto repeatAddressFinding;
    }
    FAIL_MSG("Could not open %s for %s UDP: %s", iface.c_str(), addrFam(hints.ai_family), err_str.c_str());
    return 0;
  }

  // handle multicast membership(s)
  if (multicast){
    struct ipv6_mreq mreq6;
    struct ip_mreq mreq4;
    memset(&mreq4, 0, sizeof(mreq4));
    memset(&mreq6, 0, sizeof(mreq6));
    struct addrinfo *reslocal, *resmulti;
    if ((addr_ret = getaddrinfo(iface.c_str(), 0, &hints, &resmulti)) != 0){
      WARN_MSG("Unable to parse multicast address: %s", gai_strmagic(addr_ret));
      close();
      return 0;
    }

    if (!multicastInterfaces.length()){
      if (family == AF_INET6){
        memcpy(&mreq6.ipv6mr_multiaddr, &((sockaddr_in6 *)resmulti->ai_addr)->sin6_addr,
               sizeof(mreq6.ipv6mr_multiaddr));
        if (setsockopt(sock, IPPROTO_IPV6, IPV6_JOIN_GROUP, (char *)&mreq6, sizeof(mreq6)) != 0){
          FAIL_MSG("Unable to register for IPv6 multicast on all interfaces: %s", strerror(errno));
          close();
        }
      }else{
        mreq4.imr_multiaddr = ((sockaddr_in *)resmulti->ai_addr)->sin_addr;
        mreq4.imr_interface.s_addr = INADDR_ANY;
        if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char *)&mreq4, sizeof(mreq4)) != 0){
          FAIL_MSG("Unable to register for IPv4 multicast on all interfaces: %s", strerror(errno));
          close();
        }
      }
    }else{
      size_t nxtPos = std::string::npos;
      bool atLeastOne = false;
      for (size_t loc = 0; loc != std::string::npos; loc = (nxtPos == std::string::npos ? nxtPos : nxtPos + 1)){
        nxtPos = multicastInterfaces.find(',', loc);
        std::string curIface =
            multicastInterfaces.substr(loc, (nxtPos == std::string::npos ? nxtPos : nxtPos - loc));
        // do a bit of filtering for IPv6, removing the []-braces, if any
        if (curIface[0] == '['){
          if (curIface[curIface.size() - 1] == ']'){
            curIface = curIface.substr(1, curIface.size() - 2);
          }else{
            curIface = curIface.substr(1, curIface.size() - 1);
          }
        }
        if (family == AF_INET6){
          INFO_MSG("Registering for IPv6 multicast on interface %s", curIface.c_str());
          if ((addr_ret = getaddrinfo(curIface.c_str(), 0, &hints, &reslocal)) != 0){
            WARN_MSG("Unable to resolve IPv6 interface address %s: %s", curIface.c_str(), gai_strmagic(addr_ret));
            continue;
          }
          memcpy(&mreq6.ipv6mr_multiaddr, &((sockaddr_in6 *)resmulti->ai_addr)->sin6_addr,
                 sizeof(mreq6.ipv6mr_multiaddr));
          mreq6.ipv6mr_interface = ((sockaddr_in6 *)reslocal->ai_addr)->sin6_scope_id;
          if (setsockopt(sock, IPPROTO_IPV6, IPV6_JOIN_GROUP, (char *)&mreq6, sizeof(mreq6)) != 0){
            FAIL_MSG("Unable to register for IPv6 multicast on interface %s (%u): %s", curIface.c_str(),
                     ((sockaddr_in6 *)reslocal->ai_addr)->sin6_scope_id, strerror(errno));
          }else{
            atLeastOne = true;
          }
        }else{
          INFO_MSG("Registering for IPv4 multicast on interface %s", curIface.c_str());
          if ((addr_ret = getaddrinfo(curIface.c_str(), 0, &hints, &reslocal)) != 0){
            WARN_MSG("Unable to resolve IPv4 interface address %s: %s", curIface.c_str(), gai_strmagic(addr_ret));
            continue;
          }
          mreq4.imr_multiaddr = ((sockaddr_in *)resmulti->ai_addr)->sin_addr;
          mreq4.imr_interface = ((sockaddr_in *)reslocal->ai_addr)->sin_addr;
          if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (char *)&mreq4, sizeof(mreq4)) != 0){
            FAIL_MSG("Unable to register for IPv4 multicast on interface %s: %s", curIface.c_str(),
                     strerror(errno));
          }else{
            atLeastOne = true;
          }
        }
        if (!atLeastOne){close();}
        freeaddrinfo(reslocal); // free resolved interface addr
      }// loop over all interfaces
    }
    freeaddrinfo(resmulti); // free resolved multicast addr
  }
  return bindAddr.port();
}

void Socket::UDPConnection::setMulticastTTL(size_t ttl){
  int iVal = ttl;
  setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &iVal, sizeof(iVal));
  if (iVal <= 1){
    bool bVal = true;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &bVal, sizeof(bVal));
  }
}

bool Socket::UDPConnection::connect(){
  if (!recvAddr.size() || !destAddr.size()){
    WARN_MSG("Attempting to connect a UDP socket without local and/or remote address!");
    return false;
  }
  if (family == AF_INET6) {
    const int optval = 0;
    if (setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, &optval, sizeof(optval)) < 0) {
      WARN_MSG("Could not set IPv6 UDP socket to be dual-stack! %s", strerror(errno));
    }
  }
  if (::bind(sock, recvAddr, recvAddr.size())) {
    FAIL_MSG("Failed to bind socket %d to %s: %s", sock, recvAddr.toString().c_str(), strerror(errno));
    return false;
  }
  if (::connect(sock, destAddr, destAddr.size())) {
    FAIL_MSG("Failed to connect socket %d to %s: %s", sock, destAddr.toString().c_str(), strerror(errno));
    return false;
  }
  INFO_MSG("Connected UDP socket %d: %s <-> %s", sock, recvAddr.toString().c_str(), destAddr.toString().c_str());
  isConnected = true;
  return true;
}


/// Attempt to receive a UDP packet.
/// This will automatically allocate or resize the internal data buffer if needed.
/// If a packet is received, it will be placed in the "data" member, with it's length in "data_len".
/// \return True if a packet was received, false otherwise.
bool Socket::UDPConnection::Receive(){
  if (pretendReceive){
    pretendReceive = false;
    return onData();
  }
  if (sock == -1){return false;}
  data.truncate(0);
  if (isConnected){
    int r = recv(sock, data, data.rsize(), MSG_TRUNC | MSG_DONTWAIT);
    if (r == -1){
      if (errno != EAGAIN){
        if (errno == ECONNREFUSED){
          close();
          return false;
        }
        INFO_MSG("UDP receive: %d (%s)", errno, strerror(errno));
      }
      return false;
    }
    if (r > 0){
      down += r;
      if (data.rsize() < (unsigned int)r) {
        size_t newSize = data.rsize() ? data.rsize() : 2048;
        while (newSize < (size_t)r && newSize <= SOCKETSIZE) { newSize *= 2; }
        INFO_MSG("Dropped UDP packet; growing UDP socket buffer from %" PRIu32 " to %zu", data.rsize(), newSize);
        data.allocate(newSize);
        return Receive();
      }
      data.append(0, r);
      return onData();
    }
    return false;
  }
  sockaddr_in6 addr;
  socklen_t destsize = sizeof(addr);
  //int r = recvfrom(sock, data, data.rsize(), MSG_TRUNC | MSG_DONTWAIT, (sockaddr *)&addr, &destsize);
  msghdr mHdr;
  memset(&mHdr, 0, sizeof(mHdr));
  char ctrl[0x100];
  iovec dBufs;
  dBufs.iov_base = data;
  dBufs.iov_len = data.rsize();
  mHdr.msg_name = &addr;
  mHdr.msg_namelen = destsize;
  mHdr.msg_control = ctrl;
  mHdr.msg_controllen = 0x100;
  mHdr.msg_iov = &dBufs;
  mHdr.msg_iovlen = 1;
  int r = recvmsg(sock, &mHdr, MSG_TRUNC | MSG_DONTWAIT);
  destsize = mHdr.msg_namelen;
  if (r == -1){
    if (errno != EAGAIN){INFO_MSG("UDP receive: %d (%s)", errno, strerror(errno));}
    return false;
  }
  if (autoSwitch && destAddr.size() && destsize) { destAddr.assign(&addr, destsize); }
#ifdef HASPKTINFO
  if (recvAddr.size()){
    for (struct CMSGHDR *cmsg = CMSG_FIRSTHDR(&mHdr); cmsg != NULL; cmsg = CMSG_NXTHDR(&mHdr, cmsg)) {
      if (cmsg->cmsg_level == IPPROTO_IP && cmsg->cmsg_type == IP_PKTINFO){
        struct in_pktinfo* pi = (in_pktinfo*)CMSG_DATA(cmsg);
        if (family == AF_INET6){
          struct sockaddr_in6 *recvCast = (sockaddr_in6 *)(sockaddr *)recvAddr;
          recvCast->sin6_port = htons(bindAddr.port());
          recvCast->sin6_family = AF_INET6;
#if defined(_WIN32) || defined(__CYGWIN__)
          memcpy(((char *)&(recvCast->sin6_addr)) + 12, &(pi->ipi_addr), sizeof(pi->ipi_addr));
#else
          memcpy(((char*)&(recvCast->sin6_addr)) + 12, &(pi->ipi_spec_dst), sizeof(pi->ipi_spec_dst));
#endif
          memset((void*)&(recvCast->sin6_addr), 0, 10);
          memset((char*)&(recvCast->sin6_addr) + 10, 255, 2);
        }else{
          struct sockaddr_in *recvCast = (sockaddr_in *)(sockaddr *)recvAddr;
          recvCast->sin_port = htons(bindAddr.port());
          recvCast->sin_family = AF_INET;
#if defined(_WIN32) || defined(__CYGWIN__)
          memcpy(((char *)&(recvCast->sin_addr)), &(pi->ipi_addr), sizeof(pi->ipi_addr));
#else
          memcpy(((char *)&(recvCast->sin_addr)), &(pi->ipi_spec_dst), sizeof(pi->ipi_spec_dst));
#endif
        }
        recvInterface = pi->ipi_ifindex;
        hasReceiveData = true;
      }
      if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_PKTINFO){
        struct in6_pktinfo* pi = (in6_pktinfo*)CMSG_DATA(cmsg);
        struct sockaddr_in6 *recvCast = (sockaddr_in6 *)(sockaddr *)recvAddr;
        recvCast->sin6_family = AF_INET6;
        recvCast->sin6_port = htons(bindAddr.port());
        memcpy(&(recvCast->sin6_addr), &(pi->ipi6_addr), sizeof(pi->ipi6_addr));
        recvInterface = pi->ipi6_ifindex;
        hasReceiveData = true;
      }
    }
  }
#endif
  down += r;
  // Handle UDP packets that are too large
  if (data.rsize() < (unsigned int)r) {
    size_t newSize = data.rsize() ? data.rsize() : 2048;
    while (newSize < (size_t)r && newSize <= SOCKETSIZE) { newSize *= 2; }
    INFO_MSG("Dropped UDP packet; growing UDP socket buffer from %" PRIu32 " to %zu", data.rsize(), newSize);
    data.allocate(newSize);
    return Receive();
  }
  data.append(0, r);
  return onData();
}

bool Socket::UDPConnection::onData(){
  wasEncrypted = false;
  if (!data.size()){return false;}
  int r = data.size();
#ifdef SSL
  uint8_t fb = 0;
  if (r){fb = (uint8_t)data[0];}
  if (r && hasDTLS && fb > 19 && fb < 64){
    bool hs = handshakeComplete();
    if (fb == 23 && !hs){
      // Received application data (first byte = 23) without prior handshake
      // Use it as-is so we can attempt to do something with it
      return true;
    }
    nextDTLSRead.push_back(data);
    // Handshake completed? Attempt decrypt.
    if (hs){
      int read = mbedtls_ssl_read(&ssl_ctx, (unsigned char *)(char*)data, data.size());
      if (read <= 0){
        // Non-encrypted read (encrypted read fail)
        return true;
      }
      // Encrypted read success
      wasEncrypted = true;
      data.truncate(read);
      return true;
    }
    // Complete dTLS handshake
    do{
      r = mbedtls_ssl_handshake(&ssl_ctx);
      switch (r){
      case 0:{ // Handshake complete
        INFO_MSG("dTLS handshake complete!");

#if !HAVE_UPSTREAM_MBEDTLS_SRTP
        int extrRes = 0;
        uint8_t keying_material[MBEDTLS_DTLS_SRTP_MAX_KEY_MATERIAL_LENGTH];
        size_t keying_material_len = sizeof(keying_material);
        extrRes = mbedtls_ssl_get_dtls_srtp_key_material(&ssl_ctx, keying_material, &keying_material_len);
        if (extrRes){
          char mbedtls_msg[1024];
          mbedtls_strerror(extrRes, mbedtls_msg, sizeof(mbedtls_msg));
          WARN_MSG("dTLS could not extract keying material: %s", mbedtls_msg);
          return Receive();
        }

        mbedtls_ssl_srtp_profile srtp_profile = mbedtls_ssl_get_dtls_srtp_protection_profile(&ssl_ctx);
        switch (srtp_profile){
        case MBEDTLS_SRTP_AES128_CM_HMAC_SHA1_80:{
          cipher = "SRTP_AES128_CM_SHA1_80";
          break;
        }
        case MBEDTLS_SRTP_AES128_CM_HMAC_SHA1_32:{
          cipher = "SRTP_AES128_CM_SHA1_32";
          break;
        }
        default:{
          WARN_MSG("Unhandled SRTP profile, cannot extract keying material.");
          return Receive();
        }
        }
#else
        uint8_t keying_material[MBEDTLS_TLS_SRTP_MAX_MKI_LENGTH] = {};
        mbedtls_dtls_srtp_info info = {};
        mbedtls_ssl_get_dtls_srtp_negotiation_result(&ssl_ctx, &info);

        if (mbedtls_ssl_tls_prf(tls_prf_type, master_secret, sizeof(master_secret), "EXTRACTOR-dtls_srtp", randbytes,sizeof( randbytes ), keying_material, sizeof( keying_material )) != 0){
          ERROR_MSG("mbedtls_ssl_tls_prf failed to create keying_material");
          return Receive();
        }
#if MBEDTLS_VERSION_MAJOR > 2
        mbedtls_ssl_srtp_profile chosen_profile = info.private_chosen_dtls_srtp_profile;
#else
        mbedtls_ssl_srtp_profile chosen_profile = info.chosen_dtls_srtp_profile;
#endif
        switch (chosen_profile){
        case MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_80:{
          cipher = "SRTP_AES128_CM_SHA1_80";
          break;
        }
        case MBEDTLS_TLS_SRTP_AES128_CM_HMAC_SHA1_32:{
          cipher = "SRTP_AES128_CM_SHA1_32";
          break;
        }
        case MBEDTLS_TLS_SRTP_UNSET: {
          WARN_MSG("Wasn't able to negotiate the use of DTLS-SRTP");
          return Receive();
        }
        default:{
          WARN_MSG("Unhandled SRTP profile: %hu, cannot extract keying material.", chosen_profile);
          return Receive();
        }
        }
#endif

        remote_key.assign((char *)(&keying_material[0]) + 0, 16);
        local_key.assign((char *)(&keying_material[0]) + 16, 16);
        remote_salt.assign((char *)(&keying_material[0]) + 32, 14);
        local_salt.assign((char *)(&keying_material[0]) + 46, 14);
        return Receive(); // No application-level data to read
      }
      case MBEDTLS_ERR_SSL_HELLO_VERIFY_REQUIRED:{
        dTLSReset();
        return Receive(); // No application-level data to read
      }
      case MBEDTLS_ERR_SSL_WANT_READ:{
        return Receive(); // No application-level data to read
      }
      default:{
        char mbedtls_msg[1024];
        mbedtls_strerror(r, mbedtls_msg, sizeof(mbedtls_msg));
        INFO_MSG("dTLS could not handshake (%d): %s", r, mbedtls_msg);
        return Receive(); // No application-level data to read
      }
      }
    }while (r == MBEDTLS_ERR_SSL_WANT_WRITE);
  }
#endif
  return r > 0;
}

int Socket::UDPConnection::getSock(){
  return sock;
}

/// Swaps the file descriptors of the given sockets and updates their internal state to match
void Socket::UDPConnection::swapSocket(Socket::UDPConnection & o){
  if (sock < 0 || o.sock < 0){
    WARN_MSG("Refusing to swap UDP sockets %d and %d since at least one is invalid", sock, o.sock);
    return;
  }
  // Dup the local socket to a temp fd
  int newHere = dup(sock);
  // then dup2 to actually swap the two
  dup2(o.sock, sock);
  dup2(newHere, o.sock);
  // Finally, close the temp fd that we no longer need
  ::close(newHere);

  // Now the swap is complete, but we should also update the remote/local addresses accordingly
  recvAddr.swap(o.recvAddr);
  destAddr.swap(o.destAddr);

  int tmpFam = family;
  family = o.family;
  o.family = tmpFam;

}

