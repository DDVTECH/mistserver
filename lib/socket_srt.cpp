#include "socket_srt.h"

#include "config.h"
#include "defines.h"
#include "http_parser.h"
#include "json.h"
#include "procs.h"
#include "timing.h"
#include "triggers.h"

#include <cstdlib>
#include <sstream>

#define INVALID_SRT_SOCKET -1

/// Calls gai_strerror with the given argument, calling regular strerror on the global errno as needed
static const char *gai_strmagic(int errcode){
  if (errcode == EAI_SYSTEM){
    return strerror(errno);
  }else{
    return gai_strerror(errcode);
  }
}

namespace Socket{
  namespace SRT{
    bool isInited = false;

    // Both Init and Cleanup functions are called implicitly if not done ourselves.
    // SRT documentation states explicitly that this is unreliable behaviour
    bool libraryInit(){
      if (!isInited){
        Util::Procs::blockSignals();
        int res = srt_startup();
        Util::Procs::unblockSignals();
        if (res == -1){ERROR_MSG("Unable to initialize SRT Library!");}
        isInited = (res != -1);

        /// \todo Add debug levels for the srt library.
        // srt_setloghandler(0, [](void* opaque, int level, const char* file, int line, const char*
        // area, const char* message){ INFO_MSG("%s", message);
        // });
        // srt_setloglevel(LOG_DEBUG_TRACE);
        // // use Util::printDebugLevel;
      }
      INFO_MSG("Initialized libsrt version %s", SRT_VERSION_STRING);
      return isInited;
    }

    bool libraryCleanup(){
      if (isInited){
        alarm(2);
        srt_cleanup();
        isInited = false;
      }
      return true;
    }

    std::string configureSocketLoop(SRTSOCKET _sock, const paramList & _params, SRT::SockOpt::Binding _binding) {
      std::string errMsg;
      std::vector<SocketOption> allSrtOptions = srtOptions();
      for (std::vector<SocketOption>::iterator it = allSrtOptions.begin(); it != allSrtOptions.end(); it++) {
        if (it->binding == _binding && _params.count(it->name)) {
          if (!it->apply(_sock, _params.at(it->name))) { errMsg += it->name + " "; }
        }
      }
      return errMsg;
    }

  }// namespace SRT

  template <typename T> std::string asString(const T &val){
    std::stringstream x;
    x << val;
    return x.str();
  }

  sockaddr_in createInetAddr(const std::string &_host, int _port){
    sockaddr_in res;
    memset(&res, 0, sizeof res);
    struct addrinfo *result, *rp, hints;
    std::stringstream ss;
    ss << _port;

    memset(&hints, 0, sizeof(struct addrinfo));
    hints.ai_family = AF_INET6;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_ADDRCONFIG | AI_ALL;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_canonname = NULL;
    hints.ai_addr = NULL;
    hints.ai_next = NULL;
    int s = getaddrinfo(_host.c_str(), ss.str().c_str(), &hints, &result);
    if (s != 0){
      hints.ai_family = AF_UNSPEC;
      s = getaddrinfo(_host.c_str(), ss.str().c_str(), &hints, &result);
      if (s != 0){
        FAIL_MSG("Could not connect SRT socket to %s:%i! Error: %s", _host.c_str(), _port, gai_strmagic(s));
        return res;
      }
    }

    for (rp = result; rp != NULL; rp = rp->ai_next){
      size_t maxSize = rp->ai_addrlen;
      if (maxSize > sizeof(res)){maxSize = sizeof(res);}
      memcpy(&res, rp->ai_addr, maxSize);
      break;
    }
    freeaddrinfo(result);
    return res;
  }

  std::string interpretSRTMode(const std::string &_mode, const std::string &_host, const std::string &_adapter){
    if (_mode == "client" || _mode == "caller"){return "caller";}
    if (_mode == "server" || _mode == "listener"){return "listener";}
    if (_mode == "rendezvouz"){return "rendezvous";}
    if (_mode != "default"){return "";}
    if (_host == ""){return "listener";}
    if (_adapter != ""){return "rendezvous";}
    return "caller";
  }

  std::string interpretSRTMode(const HTTP::URL &u){
    paramList params;
    HTTP::parseVars(u.args, params);
    return interpretSRTMode(params.count("mode") ? params.at("mode") : "default", u.host, "");
  }

  SRTConnection::SRTConnection(){
    initializeEmpty();
    lastGood = Util::bootMS();
  }

  // Copy constructor
  SRTConnection::SRTConnection(const SRTConnection &rhs){
    initializeEmpty();
    *this = rhs;
  }

  // Assignment constructor
  SRTConnection &SRTConnection::operator=(const SRTConnection &rhs){
    close();
    initializeEmpty();
    if (!rhs){return *this;}
    remoteaddr = rhs.remoteaddr;
    direction = rhs.direction;
    sock = rhs.sock;
    HIGH_MSG("COPIED SRT socket %d", sock);
    performanceMonitor = rhs.performanceMonitor;
    host = rhs.host;
    prev_pktseq = rhs.prev_pktseq;
    lastGood = rhs.lastGood;
    chunkTransmitSize = rhs.chunkTransmitSize;
    adapter = rhs.adapter;
    modeName = rhs.modeName;
    timeout = rhs.timeout;
    tsbpdMode = rhs.tsbpdMode;
    params = rhs.params;
    blocking = rhs.blocking;
    getBinHost();
    return *this;
  }


  SRTConnection::SRTConnection(const std::string &_host, int _port, const std::string &_direction,
                               const std::map<std::string, std::string> &_params){
    initializeEmpty();
    connect(_host, _port, _direction, _params);
  }

  int local_listen_callback(void *ptrs, SRTSOCKET ns, int hs_version, const struct sockaddr *peeraddr, const char *streamid) {
    ((void **)ptrs)[2] = ((char *)0) + ns;
    if (Triggers::shouldTrigger("SRT_ACCEPT")) {
      paramList & P = *((paramList *)((void **)ptrs)[0]);
      const Socket::Address & localAddr = ((UDPConnection *)((void **)ptrs)[1])->getLocalAddr();
      const Socket::Address & remoteAddr = ((UDPConnection *)((void **)ptrs)[1])->getRemoteAddr();
      std::string sid(streamid);
      Util::replace(sid, "\n", "\\n");
      std::string payload = localAddr.toString() + "\n" + remoteAddr.toString() + "\n" + sid;
      std::string newArgs;
      Triggers::doTrigger("SRT_ACCEPT", payload, "", false, newArgs);
      if (!newArgs.size()) { return -1; }
      HTTP::parseVars(newArgs, P);
      std::string errMsg = SRT::configureSocketLoop(ns, P, SRT::SockOpt::PRE);
      if (errMsg.size()) { WARN_MSG("Failed to set the following options: %s", errMsg.c_str()); }
    }
    return 0;
  }

  SRTConnection::SRTConnection(Socket::UDPConnection & _udpsocket, const std::string &_direction, const paramList &_params){
    initializeEmpty();
    direction = "output";
    handleConnectionParameters("", _params);
    HIGH_MSG("Opening SRT connection in %s mode (%s) on socket %d", modeName.c_str(), direction.c_str(), _udpsocket.getSock());

    // Copy address from UDP socket
    remoteaddr = _udpsocket.getRemoteAddr();
    HIGH_MSG("SRT remote address: %s", remoteaddr.toString().c_str());

    Util::Procs::blockSignals();
    sock = srt_create_socket();
    Util::Procs::unblockSignals();
    HIGH_MSG("Opened SRT socket %d", sock);

    if (_direction == "rendezvous"){
      bool v = true;
      srt_setsockopt(sock, 0, SRTO_RENDEZVOUS, &v, sizeof v);
    }

    if (preConfigureSocket() == SRT_ERROR){
      ERROR_MSG("Error configuring SRT socket");
      return;
    }

    srt_bind_acquire(sock, _udpsocket.getSock());
    if (sock == SRT_INVALID_SOCK){
      ERROR_MSG("Error creating an SRT socket from bound UDP socket");
      return;
    }

    lastGood = Util::bootMS();
    if (_direction == "rendezvous"){return;}
    {
      // Install callback for handling SRT_ACCEPT trigger
      ptrs[0] = &params;
      ptrs[1] = &_udpsocket;
      ptrs[2] = 0;
      srt_listen_callback(sock, local_listen_callback, ptrs);
      srt_listen(sock, 1);
      SRTSOCKET tmpSock = srt_accept_bond(&sock, 1, 10000);
      if (tmpSock == INVALID_SRT_SOCKET) {
        INFO_MSG("Did not accept: %s", srt_getlasterror_str());
        sock = -1;
        if (ptrs[2]) {
          Util::logExitReason(ER_CLEAN_EOF, "rejected while establishing SRT connection");
        } else {
          Util::logExitReason(ER_CLEAN_EOF, "timeout while establishing SRT connection");
        }
        return;
      }
      HIGH_MSG("Opened SRT socket %d", tmpSock);
      close();
      sock = tmpSock;
    }

    if (sock == SRT_INVALID_SOCK){
      FAIL_MSG("SRT error: %s", srt_getlasterror_str());
      return;
    }

    if (postConfigureSocket() == SRT_ERROR){
      ERROR_MSG("Error during postconfigure socket");
      return;
    }
    HIGH_MSG("UDP to SRT socket conversion %" PRId32 ": %s", sock, getStateStr());
  }

  const char * SRTConnection::getStateStr(){
    if (rejectReason){return srt_rejectreason_str(rejectReason);}
    if (closedByRemote) { return "closed_by_remote"; }
    if (sock == INVALID_SRT_SOCKET){return "invalid / closed";}
    int state = srt_getsockstate(sock);
    switch (state){
      case SRTS_INIT: return "init";
      case SRTS_OPENED: return "opened";
      case SRTS_LISTENING: return "listening";
      case SRTS_CONNECTING: return "connecting";
      case SRTS_CONNECTED: return "connected";
      case SRTS_BROKEN: return "broken";
      case SRTS_CLOSING: return "closing";
      case SRTS_CLOSED: return "closed";
      case SRTS_NONEXIST: return "does not exist";
#ifdef HAS_SRT_SHUTDOWN
      case SRTS_SHUTDOWN: return "closed_by_remote";
#endif
    }
    return "unknown";
  }

  SRTConnection::SRTConnection(SRTSOCKET alreadyConnected){
    initializeEmpty();
    sock = alreadyConnected;
    HIGH_MSG("COPIED SRT socket %d", sock);
  }

  std::string SRTConnection::getStreamName(){
    int sNameLen = 512;
    char sName[512];
    int optRes = srt_getsockflag(sock, SRTO_STREAMID, (void *)sName, &sNameLen);
    if (optRes != -1 && sNameLen){return sName;}
    return "";
  }

  std::string SRTConnection::getBinHost() {
    char tmpBuffer[17] = "\000\000\000\000\000\000\000\000\000\000\377\377\000\000\000\000";
    switch (remoteaddr.family()) {
      case AF_INET: memcpy(tmpBuffer + 12, remoteaddr.ipPtr(), 4); break;
      case AF_INET6: memcpy(tmpBuffer, remoteaddr.ipPtr(), 16); break;
      default: memset(tmpBuffer, 0, 16); break;
    }
    return std::string(tmpBuffer, 16);
  }

  size_t SRTConnection::RecvNow(){

    bool blockState = blocking;
    if (!blockState){setBlocking(true);}

    SRT_MSGCTRL mc = srt_msgctrl_default;
    int32_t receivedBytes = srt_recvmsg2(sock, recvbuf, 5000, &mc);

    //if (prev_pktseq != 0 && (mc.pktseq - prev_pktseq > 1)){WARN_MSG("Packet lost");}
    prev_pktseq = mc.pktseq;

    if (!blockState){setBlocking(blockState);}
    if (receivedBytes == -1){
      int err = srt_getlasterror(0);
      if (err == SRT_ECONNLOST){
        close();
        return 0;
      }
      if (err == SRT_ENOCONN){
        if (Util::bootMS() > lastGood + 5000){
          ERROR_MSG("SRT connection timed out");
          timedOut = true;
        }
        return 0;
      }
      if (err == SRT_EASYNCRCV){return 0;}
      ERROR_MSG("Unable to receive data over socket: %s", srt_getlasterror_str());
      if (srt_getsockstate(sock) != SRTS_CONNECTED){close();}
      return 0;
    }
    if (receivedBytes == 0){
      closedByRemote = true;
      close();
      return 0;
    }else{
      lastGood = Util::bootMS();
    }
    return receivedBytes;
  }

  bool SRTConnection::connected() const{
    if (sock == -1 || timedOut){return false;}
    int state = srt_getsockstate(sock);
    switch (state){
    case SRTS_BROKEN:
    case SRTS_CLOSING:
    case SRTS_CLOSED:
    case SRTS_NONEXIST:
      return false;
    default:
      return true;
    }
  }
  
  bool SRTConnection::readable(){
    if (!connected()){return false;}
    if (eid == -1){
      eid = srt_epoll_create();
      if (eid == -1){return false;}
      int events = SRT_EPOLL_IN;
      if (srt_epoll_add_usock(eid, sock, &events)){
        FAIL_MSG("Could not add SRT socket to srt_epoll instance!");
        close();
      }
    }
    SRT_EPOLL_EVENT rEvents;
    int ret = srt_epoll_uwait(eid, &rEvents, 1, 0);
    if (ret > 0){return true;}
    if (ret < 0){
      WARN_MSG("Failure waiting for SRT socket with srt_epoll: %s", srt_getlasterror_str());
      close();
    }
    return false;
  }

  bool SRTConnection::open() {
    close();

    Util::Procs::blockSignals();
    sock = srt_create_socket();
    Util::Procs::unblockSignals();
    if (sock == SRT_INVALID_SOCK) {
      ERROR_MSG("Error creating an SRT socket");
      return false;
    }
    HIGH_MSG("Opened SRT socket %d", sock);
    setBlocking(true);

    if (preConfigureSocket() == SRT_ERROR) {
      ERROR_MSG("Error configuring SRT socket");
      return false;
    }
    return true;
  }

  ///Attempts a read, obeying the current blocking setting.
  ///May result in socket being disconnected when connection was lost during read.
  ///Returns amount of bytes actually read
  size_t SRTConnection::Recv(){
    SRT_MSGCTRL mc = srt_msgctrl_default;
    int32_t receivedBytes = srt_recvmsg2(sock, recvbuf, 5000, &mc);
    prev_pktseq = mc.pktseq;
    if (receivedBytes == -1){
      int err = srt_getlasterror(0);
      if (err == SRT_EASYNCRCV){return 0;}
      if (err == SRT_ECONNLOST){
        INFO_MSG("SRT connection %d lost", sock);
        close();
        return 0;
      }
      if (err == SRT_ENOCONN){
        if (Util::bootMS() > lastGood + 5000){
          ERROR_MSG("SRT connection timed out (%s) - closing", getStateStr());
          timedOut = true;
        }
        return 0;
      }
      ERROR_MSG("Unable to receive data over socket: %s", srt_getlasterror_str());
      if (srt_getsockstate(sock) != SRTS_CONNECTED){close();}
      return 0;
    }
    if (receivedBytes == 0){
      closedByRemote = true;
      INFO_MSG("SRT connection %d closed", sock);
      close();
      return 0;
    }else{
      lastGood = Util::bootMS();
    }
    return receivedBytes;
  }

  void SRTConnection::connect(const std::string &_host, int _port, const std::string &_direction,
                              const std::map<std::string, std::string> &_params){
    direction = _direction;
    timedOut = false;
    handleConnectionParameters(_host, _params);
    HIGH_MSG("Opening SRT connection %s in %s mode on %s:%d", modeName.c_str(), direction.c_str(),
             _host.c_str(), _port);

#ifdef __CYGWIN__
    std::deque<Socket::Address> addrs = Socket::getAddrs(_host, _port, AF_INET);
    std::deque<Socket::Address> addrs6 = Socket::getAddrs(_host, _port, AF_INET6);
    addrs.insert(addrs.end(), addrs6.begin(), addrs6.end());
#else
    std::deque<Socket::Address> addrs = Socket::getAddrs(_host, _port);
#endif

    if (modeName == "caller"){
      setBlocking(true);
      for (auto & it : addrs) {
        remoteaddr = it;
        if (!open()) { return; }
        HIGH_MSG("Going to connect sock %d", sock);
        Util::Procs::blockSignals();
        int connResult = srt_connect(sock, remoteaddr, remoteaddr.size());
        Util::Procs::unblockSignals();
        if (connResult != SRT_ERROR) {
          if (postConfigureSocket() == SRT_ERROR){ERROR_MSG("Error during postconfigure socket");}
          INFO_MSG("Caller SRT socket %" PRId32 " %s targetting %s:%u -> %s", sock, getStateStr(), _host.c_str(), _port,
                   it.toString().c_str());
          lastGood = Util::bootMS();
          return;
        }
        close();
      }
      ERROR_MSG("Can't connect SRT socket to any address for %s", _host.c_str());
      return;
    }
    if (modeName == "listener") {
      for (auto & it : addrs) {
        remoteaddr = it;
        HIGH_MSG("Going to bind a server on %s:%u", _host.c_str(), _port);

        if (!open()) { return; }
        if (srt_bind(sock, remoteaddr, remoteaddr.size()) == SRT_ERROR) {
          close();
          ERROR_MSG("Can't connect SRT Socket: %s", srt_getlasterror_str());
          continue;
        }
        if (srt_listen(sock, 100) == SRT_ERROR){
          close();
          ERROR_MSG("Can not listen on Socket");
          continue;
        }
        INFO_MSG("Listener SRT socket success @ %s:%u", _host.c_str(), _port);
        lastGood = Util::bootMS();
        return;
      }
    }
    ERROR_MSG("Invalid mode parameter. Use 'caller' or 'listener'");
  }

  void SRTConnection::connect(const Socket::Address & addr, const std::string & _direction,
                              const std::map<std::string, std::string> & _params) {
    direction = _direction;
    timedOut = false;
    handleConnectionParameters(addr.host(), _params);
    HIGH_MSG("Opening SRT connection %s in %s mode on %s", modeName.c_str(), direction.c_str(), addr.toString().c_str());

    if (modeName == "caller") {
      setBlocking(true);
      remoteaddr = addr;
      if (!open()) { return; }
      HIGH_MSG("Going to connect sock %d", sock);
      Util::Procs::blockSignals();
      int connResult = srt_connect(sock, remoteaddr, remoteaddr.size());
      Util::Procs::unblockSignals();
      if (connResult != SRT_ERROR) {
        if (postConfigureSocket() == SRT_ERROR) { ERROR_MSG("Error during postconfigure socket"); }
        INFO_MSG("Caller SRT socket %" PRId32 " %s targetting %s", sock, getStateStr(), addr.toString().c_str());
        lastGood = Util::bootMS();
        return;
      }
      close();
      ERROR_MSG("Can't connect SRT socket to %s", addr.toString().c_str());
      return;
    }
    if (modeName == "listener") {
      remoteaddr = addr;
      HIGH_MSG("Going to bind a server on %s", addr.toString().c_str());

      if (!open()) { return; }
      if (srt_bind(sock, remoteaddr, remoteaddr.size()) == SRT_ERROR) {
        close();
        ERROR_MSG("Can't connect SRT Socket: %s", srt_getlasterror_str());
        return;
      }
      if (srt_listen(sock, 100) == SRT_ERROR) {
        close();
        ERROR_MSG("Can not listen on Socket");
        return;
      }
      INFO_MSG("Listener SRT socket success @ %s", addr.toString().c_str());
      lastGood = Util::bootMS();
      return;
    }
    ERROR_MSG("Invalid mode parameter. Use 'caller' or 'listener'");
  }

  void SRTConnection::SendNow(const std::string &data){SendNow(data.data(), data.size());}

  bool SRTConnection::flush(uint64_t maxWaitMs) {
    uint64_t deadline = Util::bootMS() + maxWaitMs;
    while (connected()) {
      size_t blocks = 0, bytes = 0;
      if (srt_getsndbuffer(sock, &blocks, &bytes) == SRT_ERROR) { return false; }
      if (!blocks) {
        int peerLatency = 0;
        int optLen = sizeof(peerLatency);
        if (srt_getsockflag(sock, SRTO_PEERLATENCY, &peerLatency, &optLen) == SRT_ERROR) { peerLatency = 120; }
        uint64_t releaseAt = std::min(Util::bootMS() + peerLatency + 50, deadline);
        while (connected() && Util::bootMS() < releaseAt) { Util::sleep(10); }
        return true;
      }
      if (Util::bootMS() > deadline) {
        WARN_MSG("Closing SRT socket with %zu bytes still unacknowledged", bytes);
        return false;
      }
      Util::sleep(10);
    }
    return false;
  }

  void SRTConnection::SendNow(const char *data, size_t len){
    srt_clearlasterror();
    int res = srt_sendmsg2(sock, data, len, NULL);

    if (res == SRT_ERROR){
      int err = srt_getlasterror(0);
      //Do not report normal connection lost errors
      if (err == SRT_ECONNLOST){
        close();
        return;
      }
      rejectReason = srt_getrejectreason(sock);
      if (rejectReason){
        ERROR_MSG("SRT connection rejected: %s", srt_rejectreason_str(rejectReason));
        close();
        return;
      }
      if (err == SRT_ENOCONN){
        if (Util::bootMS() > lastGood + 10000){
          ERROR_MSG("SRT connection timed out - closing");
          timedOut = true;
        }
        return;
      }
//      ERROR_MSG("Unable to send data over socket %" PRId32 ": %s", sock, srt_getlasterror_str());
      if (srt_getsockstate(sock) != SRTS_CONNECTED){
        close();
        return;
      }
    }else{
      lastGood = Util::bootMS();
    }
  }

  unsigned int SRTConnection::connTime(){
    srt_bstats(sock, &performanceMonitor, false);
    return performanceMonitor.msTimeStamp / 1000;
  }

  uint64_t SRTConnection::dataUp(){return performanceMonitor.byteSentTotal;}

  uint64_t SRTConnection::dataDown(){return performanceMonitor.byteRecvTotal;}

  uint64_t SRTConnection::packetCount() {
    return direction == "output" ? performanceMonitor.pktSentUniqueTotal : performanceMonitor.pktRecvUniqueTotal;
  }

  uint64_t SRTConnection::packetLostCount() {
    return direction == "output" ? performanceMonitor.pktSndLossTotal + performanceMonitor.pktSndDropTotal
                                 : performanceMonitor.pktRcvLossTotal + performanceMonitor.pktRcvDropTotal;
  }

  uint64_t SRTConnection::packetRetransmitCount() {
    return direction == "output" ? performanceMonitor.pktRetransTotal : performanceMonitor.pktRcvRetrans;
  }

  /// Returns count of packets recovered by FEC. Only available on receiver side.
  uint64_t SRTConnection::packetRecoverCount() {
    return direction == "output" ? 0 : performanceMonitor.pktRcvFilterSupplyTotal;
  }

  /// Returns calculated estimate of current RTT.
  uint16_t SRTConnection::RTT() {
    return performanceMonitor.msRTT;
  }

  /// Returns negotiated latency.
  uint16_t SRTConnection::Latency() {
    return performanceMonitor.msSndTsbPdDelay;
  }

  void SRTConnection::initializeEmpty(){
    memset(&performanceMonitor, 0, sizeof(performanceMonitor));
    prev_pktseq = 0;
    rejectReason = 0;
    sock = SRT_INVALID_SOCK;
    eid = -1;
    chunkTransmitSize = 1316;
    blocking = false;
    timedOut = false;
    closedByRemote = false;
    timeout = 0;
  }

  void SRTConnection::setBlocking(bool _blocking) {
    // If we have an error setting the new blocking state, the state is unchanged so we return early.
    if (srt_setsockopt(sock, 0, SRTO_SNDSYN, &_blocking, sizeof _blocking) == -1){return;}
    if (srt_setsockopt(sock, 0, SRTO_RCVSYN, &_blocking, sizeof _blocking) == -1){return;}
    blocking = _blocking;
  }

  bool SRTConnection::isBlocking(){return blocking;}

  void SRTConnection::handleConnectionParameters(const std::string &_host,
                                                 const std::map<std::string, std::string> &_params){
    params = _params;
    VERYHIGH_MSG("SRT Received parameters: ");
    for (std::map<std::string, std::string>::const_iterator it = params.begin(); it != params.end(); it++){
      VERYHIGH_MSG("  %s: %s", it->first.c_str(), it->second.c_str());
    }

    adapter = (params.count("adapter") ? params.at("adapter") : "");

    modeName = interpretSRTMode((params.count("mode") ? params.at("mode") : "default"), _host, adapter);
    if (modeName == ""){
      ERROR_MSG("Invalid SRT mode encountered");
      return;
    }

    // Using strtol because the original code uses base 0 -> automatic detection of octal and hexadecimal systems.
    timeout = (params.count("timeout") ? strtol(params.at("timeout").c_str(), 0, 0) : 0);

    if (adapter == "" && modeName == "listener"){adapter = _host;}

    tsbpdMode = (params.count("tsbpd") && JSON::Value(params.at("tsbpd")).asBool());

    if ((!params.count("transtype") || params.at("transtype") != "file") && chunkTransmitSize > SRT_LIVE_DEF_PLSIZE){
      if (chunkTransmitSize > SRT_LIVE_MAX_PLSIZE){
        ERROR_MSG("Chunk size in live mode exceeds 1456 bytes!");
        return;
      }
    }
    params["payloadsize"] = asString(chunkTransmitSize);
    //This line forces the transmission type to live if unset.
    //Live is actually the default, but not explicitly setting the option means
    //that all other defaults do not get applied either, which is bad.
    if (!params.count("transtype")){params["transtype"] = "live";}
  }

  int SRTConnection::preConfigureSocket(){
    bool no = false;
    if (!tsbpdMode){
      if (srt_setsockopt(sock, 0, SRTO_TSBPDMODE, &no, sizeof no) == -1){return -1;}
    }

    linger lin;
    lin.l_linger = params.count("linger") ? atoi(params.at("linger").c_str()) : 0;
    lin.l_onoff = lin.l_linger ? 1 : 0;
    srt_setsockopt(sock, 0, SRTO_LINGER, &lin, sizeof(linger));

    std::string errMsg = SRT::configureSocketLoop(sock, params, SRT::SockOpt::PRE);
    if (errMsg.size()){
      WARN_MSG("Failed to set the following options: %s", errMsg.c_str());
      return SRT_ERROR;
    }

    if (direction == "output"){
      int v = 1;
      if (srt_setsockopt(sock, 0, SRTO_SENDER, &v, sizeof v) == SRT_ERROR){return SRT_ERROR;}
    }

    return 0;
  }

  int SRTConnection::postConfigureSocket(){
    bool no = false;
    if (srt_setsockopt(sock, 0, SRTO_SNDSYN, &no, sizeof no) == -1){return -1;}
    if (srt_setsockopt(sock, 0, SRTO_RCVSYN, &no, sizeof no) == -1){return -1;}
    if (timeout){
      if (srt_setsockopt(sock, 0, SRTO_SNDTIMEO, &timeout, sizeof timeout) == -1){return -1;}
      if (srt_setsockopt(sock, 0, SRTO_RCVTIMEO, &timeout, sizeof timeout) == -1){return -1;}
    }
    std::string errMsg = SRT::configureSocketLoop(sock, params, SRT::SockOpt::POST);
    if (errMsg.size()){
      WARN_MSG("Failed to set the following options: %s", errMsg.c_str());
      return SRT_ERROR;
    }
    return 0;
  }

  void SRTConnection::close() {
    if (sock != INVALID_SRT_SOCKET) {
#ifdef HAS_SRT_SHUTDOWN
      if (srt_getsockstate(sock) == SRTS_SHUTDOWN) { closedByRemote = true; }
#endif
      srt_bstats(sock, &performanceMonitor, false);
      HIGH_MSG("Closing SRT socket %d (state = %s)", sock, getStateStr());
      setBlocking(true);
      srt_close(sock);
      sock = INVALID_SRT_SOCKET;
    }
    if (eid != -1) {
      srt_epoll_release(eid);
      eid = -1;
    }
  }

  SRTServer::SRTServer(){}

  SRTServer::SRTServer(int fromSock){conn = SRTConnection(fromSock);}

  SRTServer::SRTServer(int port, std::string hostname, std::map<std::string, std::string> _params, bool nonblock, const std::string &_direction){
    // We always create a server as listening
    _params["mode"] = "listener";
    if (hostname == ""){hostname = "0.0.0.0";}
    conn.connect(hostname, port, _direction, _params);
    conn.setBlocking(true);
    if (!conn){
      ERROR_MSG("Unable to create socket");
      return;
    }
  }

  SRTConnection SRTServer::accept(bool nonblock, const std::string &direction){
    if (!conn){return SRTConnection();}
    struct sockaddr_in6 tmpaddr;
    int len = sizeof(tmpaddr);

    SRTConnection r(srt_accept(conn.getSocket(), (sockaddr *)&tmpaddr, &len));
    if (!r){
      if (conn.getSocket() != -1 && srt_getlasterror(0) != SRT_EASYNCRCV){
        FAIL_MSG("Error during accept: %s. Closing server socket %d.", srt_getlasterror_str(), conn.getSocket());
        close();
      }
      return r;
    }

    r.direction = direction;
    r.params = conn.params;
    r.postConfigureSocket();
    r.setBlocking(!nonblock);
    r.remoteaddr = Socket::Address((const char *)&tmpaddr, len);
    INFO_MSG("Accepted a socket coming from %s", r.remoteaddr.toString().c_str());
    r.getBinHost();
    return r;
  }

  void SRTServer::setBlocking(bool blocking){conn.setBlocking(blocking);}

  bool SRTServer::isBlocking(){return (conn ? conn.isBlocking() : false);}

  void SRTServer::close(){conn.close();}

  bool SRTServer::connected() const{return conn.connected();}

  int SRTServer::getSocket(){return conn.getSocket();}

  inline int SocketOption::setSo(int socket, int proto, int sym, const void *data, size_t size, bool isSrtOpt){
    if (isSrtOpt){return srt_setsockopt(socket, 0, SRT_SOCKOPT(sym), data, (int)size);}
    return ::setsockopt(socket, proto, sym, (const char *)data, (int)size);
  }

  bool SocketOption::extract(const std::string &v, OptionValue &val, SRT::SockOpt::Type asType){
    switch (asType){
    case SRT::SockOpt::STRING:
      val.s = v;
      val.value = val.s.data();
      val.size = val.s.size();
      break;
    case SRT::SockOpt::INT:
    case SRT::SockOpt::INT64:{
      int64_t tmp = strtol(v.c_str(), 0, 0);
      if (tmp == 0 && (!v.size() || v[0] != '0')){return false;}
      if (asType == SRT::SockOpt::INT){
        val.i = tmp;
        val.value = &val.i;
        val.size = sizeof(val.i);
      }else{
        val.l = tmp;
        val.value = &val.l;
        val.size = sizeof(val.l);
      }
    }break;
    case SRT::SockOpt::BOOL:{
      val.b = JSON::Value(v).asBool();
      val.value = &val.b;
      val.size = sizeof val.b;
    }break;
    case SRT::SockOpt::ENUM:{
      // Search value in the map. If found, set to o.
      SockOptVals::const_iterator p = valmap.find(v);
      if (p != valmap.end()){
        val.i = p->second;
        val.value = &val.i;
        val.size = sizeof val.i;
        return true;
      }
      // Fallback: try interpreting it as integer.
      return extract(v, val, SRT::SockOpt::INT);
    }
    }

    return true;
  }

  bool SocketOption::apply(int socket, const std::string &value, bool isSrtOpt){
    OptionValue o;
    int result = -1;
    if (extract(value, o, type)){
      result = setSo(socket, protocol, symbol, o.value, o.size, isSrtOpt);
    }
    return result != -1;
  }

  const std::map<std::string, int> enummap_transtype;

  std::vector<SocketOption> srtOptions(){

    static std::map<std::string, int> enummap_transtype;
    if (!enummap_transtype.size()){
      enummap_transtype["live"] = SRTT_LIVE;
      enummap_transtype["file"] = SRTT_FILE;
    }

    static std::vector<SocketOption> res;
    if (res.size()){return res;}
    res.push_back(SocketOption("transtype", 0, SRTO_TRANSTYPE, SRT::SockOpt::PRE,
                               SRT::SockOpt::ENUM, enummap_transtype));
    res.push_back(SocketOption("maxbw", 0, SRTO_MAXBW, SRT::SockOpt::PRE, SRT::SockOpt::INT64));
    res.push_back(SocketOption("pbkeylen", 0, SRTO_PBKEYLEN, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("passphrase", 0, SRTO_PASSPHRASE, SRT::SockOpt::PRE, SRT::SockOpt::STRING));

    res.push_back(SocketOption("mss", 0, SRTO_MSS, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("fc", 0, SRTO_FC, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("sndbuf", 0, SRTO_SNDBUF, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("rcvbuf", 0, SRTO_RCVBUF, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    // linger option is handled outside of the common loop, therefore commented out.
    // res.push_back(SocketOption( "linger", 0, SRTO_LINGER, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("ipttl", 0, SRTO_IPTTL, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("iptos", 0, SRTO_IPTOS, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("inputbw", 0, SRTO_INPUTBW, SRT::SockOpt::POST, SRT::SockOpt::INT64));
    res.push_back(SocketOption("oheadbw", 0, SRTO_OHEADBW, SRT::SockOpt::POST, SRT::SockOpt::INT));
    res.push_back(SocketOption("latency", 0, SRTO_LATENCY, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("tsbpdmode", 0, SRTO_TSBPDMODE, SRT::SockOpt::PRE, SRT::SockOpt::BOOL));
    res.push_back(SocketOption("tlpktdrop", 0, SRTO_TLPKTDROP, SRT::SockOpt::PRE, SRT::SockOpt::BOOL));
    res.push_back(SocketOption("snddropdelay", 0, SRTO_SNDDROPDELAY, SRT::SockOpt::POST, SRT::SockOpt::INT));
    res.push_back(SocketOption("nakreport", 0, SRTO_NAKREPORT, SRT::SockOpt::PRE, SRT::SockOpt::BOOL));
    res.push_back(SocketOption("conntimeo", 0, SRTO_CONNTIMEO, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("lossmaxttl", 0, SRTO_LOSSMAXTTL, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("rcvlatency", 0, SRTO_RCVLATENCY, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("peerlatency", 0, SRTO_PEERLATENCY, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("minversion", 0, SRTO_MINVERSION, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("streamid", 0, SRTO_STREAMID, SRT::SockOpt::PRE, SRT::SockOpt::STRING));
    res.push_back(SocketOption("congestion", 0, SRTO_CONGESTION, SRT::SockOpt::PRE, SRT::SockOpt::STRING));
    res.push_back(SocketOption("messageapi", 0, SRTO_MESSAGEAPI, SRT::SockOpt::PRE, SRT::SockOpt::BOOL));
    //    res.push_back(SocketOption("payloadsize", 0, SRTO_PAYLOADSIZE, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("kmrefreshrate", 0, SRTO_KMREFRESHRATE, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("kmpreannounce", 0, SRTO_KMPREANNOUNCE, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("enforcedencryption", 0, SRTO_ENFORCEDENCRYPTION, SRT::SockOpt::PRE,
                               SRT::SockOpt::BOOL));
    res.push_back(SocketOption("peeridletimeo", 0, SRTO_PEERIDLETIMEO, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    res.push_back(SocketOption("packetfilter", 0, SRTO_PACKETFILTER, SRT::SockOpt::PRE, SRT::SockOpt::STRING));
    // res.push_back(SocketOption( "groupconnect", 0, SRTO_GROUPCONNECT, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    // res.push_back(SocketOption( "groupstabtimeo", 0, SRTO_GROUPSTABTIMEO, SRT::SockOpt::PRE, SRT::SockOpt::INT));
    return res;
  }
}// namespace Socket
