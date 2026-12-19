#include "downloader.h"

#include "defines.h"
#include "encode.h"
#include "ev.h"
#include "timing.h"
#include <memory>

static const std::string emptyString;

namespace HTTP{

  Downloader::Downloader(){
    evLoop = 0;
    nbBlocking = false;
    resetEventVars();
    connectedPort = 0;
    dataTimeout = 5;
    retryCount = 5;
    ssl = false;
    proxied = false;
    sPtr = 0;
    char *p = getenv("http_proxy");
    if (p){
      proxyUrl = HTTP::URL(p);
      proxied = true;
      MEDIUM_MSG("Proxying through %s", proxyUrl.getUrl().c_str());
    }
  }

  bool Downloader::isProxied() const{return proxied;}

  /// Returns a reference to the internal HTTP::Parser body element
  std::string &Downloader::data(){return H.body;}

  /// Returns a const reference to the internal HTTP::Parser body element
  const std::string &Downloader::const_data() const{return H.body;}

  /// Returns the status text of the HTTP Request.
  std::string &Downloader::getStatusText(){return H.method;}

  /// Returns the status code of the HTTP Request.
  uint32_t Downloader::getStatusCode(){return atoi(H.url.c_str());}

  /// Returns true if the HTTP Request is OK
  bool Downloader::isOk() {
    uint32_t code = getStatusCode();
    return code >= 200 && code <= 299;
  }

  /// Returns the given header from the response, or empty string if it does not exist.
  std::string Downloader::getHeader(const std::string &headerName){
    return H.GetHeader(headerName);
  }

  /// Simply turns link into a HTTP::URL and calls get(const HTTP::URL&)
  bool Downloader::get(const std::string &link, Util::DataCallback &cb){
    HTTP::URL uri(link);
    return get(uri, "GET", 6, cb);
  }

  /// Sets an extra (or overridden) header to be sent with outgoing requests.
  void Downloader::setHeader(const std::string &name, const std::string &val){
    extraHeaders[name] = val;
  }

  /// Clears all extra/override headers for outgoing requests.
  void Downloader::clearHeaders(){extraHeaders.clear();}

  /// Returns a reference to the internal HTTP class instance.
  Parser &Downloader::getHTTP(){return H;}

  /// Returns a reference to the internal Socket::Connection class instance, or the override, if in use.
  Socket::Connection &Downloader::getSocket(){
    if (sPtr){return *sPtr;}
    return S;
  }

  const Socket::Connection &Downloader::getSocket() const{
    if (sPtr){return *sPtr;}
    return S;
  }

  void Downloader::clean(){
    resetEventVars();
    nbBlocking = false;
    H.headerOnly = false;
    H.Clean();
    S.close();
    S.Received().clear();
    extraHeaders.clear();
  }

  ///Sets an override to use the given socket
  void Downloader::setSocket(Socket::Connection * socketPtr){
    sPtr = socketPtr;
  }

  Downloader::~Downloader() {
    resetEventVars();
    S.close();
  }

  /// Prepares a request for the given URL, does not send anything
  void Downloader::prepareRequest(const HTTP::URL & link, const std::string & method, Socket::Connection & conn) {
    if (!canRequest(link)){return;}
    bool needSSL = (link.protocol == "https" || link.protocol == "wss");
    H.Clean();
    // Reconnect if needed
    if (!proxied || needSSL){
      if (!conn || link.host != connectedHost || link.getPort() != connectedPort || needSSL != ssl) {
        conn.close();
        conn.Received().clear();
        connectedHost = link.host;
        connectedPort = link.getPort();
#ifdef SSL
        conn.open(connectedHost, connectedPort, !nbBlocking, needSSL);
#else
        conn.open(connectedHost, connectedPort, !nbBlocking);
#endif
      }
    }else{
      if (!conn || proxyUrl.host != connectedHost || proxyUrl.getPort() != connectedPort || needSSL != ssl) {
        conn.close();
        conn.Received().clear();
        connectedHost = proxyUrl.host;
        connectedPort = proxyUrl.getPort();
        conn.open(connectedHost, connectedPort, !nbBlocking);
      }
    }
    ssl = needSSL;
    if (!conn) {
      H.method = conn.getError();
      return; // socket is closed
    }
    if (proxied && !ssl){
      H.url = link.getProxyUrl();
      if (link.port.size()){
        H.SetHeader("Host", link.host + ":" + link.port);
      }else{
        H.SetHeader("Host", link.host);
      }
    }else{
      H.url = "/" + Encodings::URL::encode(link.path, "/:=@[]");
      if (link.args.size()) {
        std::map<std::string, std::string> args;
        HTTP::parseVars(link.args, args);
        for (auto & it : args) { H.SetVar(it.first, it.second); }
      }
      if (link.port.size()){
        H.SetHeader("Host", link.host + ":" + link.port);
      }else{
        H.SetHeader("Host", link.host);
      }
    }

    if (method.size()){H.method = method;}
    if (link.host.find("mistserver") != std::string::npos){
      H.SetHeader("User-Agent", "MistServer" PACKAGE_VERSION);
    }else{
      H.SetHeader("User-Agent", APPIDENT);
    }
    H.SetHeader("X-Version", PACKAGE_VERSION);
    H.SetHeader("Accept", "*/*");
    if (authStr.size() && (link.user.size() || link.pass.size())){
      H.auth(link.user, link.pass, authStr);
    }
    if (proxyAuthStr.size() && (proxyUrl.user.size() || proxyUrl.pass.size())){
      H.auth(proxyUrl.user, proxyUrl.pass, proxyAuthStr, "Proxy-Authorization");
    }
    if (extraHeaders.size()){
      for (std::map<std::string, std::string>::iterator it = extraHeaders.begin();
           it != extraHeaders.end(); ++it){
        H.SetHeader(it->first, it->second);
      }
    }
    nbLink = link;
  }

  /// Do a HEAD request to download the HTTP headers only, returns true on success
  bool Downloader::head(const HTTP::URL &link, uint8_t maxRecursiveDepth){
    if (!canRequest(link)){return false;}
    size_t loop = 0;
    while (++loop <= retryCount){// loop while we are unsuccessful
      MEDIUM_MSG("Retrieving %s (%zu/%" PRIu32 ")", link.getUrl().c_str(), loop, retryCount);
      char attemptNo[11];
      snprintf(attemptNo, 11, "%zu", loop);
      setHeader("X-Attempt", attemptNo);
      prepareRequest(link, "HEAD", getSocket());
      H.sendRequest(getSocket());
      H.Clean();
      if (!getSocket()){
        FAIL_MSG("Could not retrieve %s: %s", link.getUrl().c_str(), getSocket().getError().c_str());
        return false;
      }
      H.headerOnly = true;
      uint64_t reqTime = Util::bootMS();
      uint64_t lastOff = getSocket().dataDown();
      while (getSocket() && Util::bootMS() < reqTime + dataTimeout*1000){
        // No data? Wait for a second or so.
        if (!getSocket().spool()){
          if (progressCallback && !progressCallback()) {
            WARN_MSG("Download aborted by callback");
            clean();
            return false;
          }
          Util::sleep(25);
          continue;
        }
        // Data! Check if we can parse it...
        if (H.Read(getSocket())){
          H.headerOnly = false;

          // If the return status code is invalid, close the socket, wipe all buffers, and return false
          if(!getStatusCode()){
            clean();
            return false;
          }

          if (shouldContinue()){
            if (maxRecursiveDepth == 0){
              FAIL_MSG("Maximum recursion depth reached");
              return false;
            }
            if (!canContinue(link)){return false;}
            if (getStatusCode() >= 300 && getStatusCode() < 400){
              return head(link.link(getHeader("Location")), --maxRecursiveDepth);
            }else{
              return head(link, --maxRecursiveDepth);
            }
          }

          if (H.protocol == "HTTP/1.0"){getSocket().close();}

          H.headerOnly = false;
          return true; // Success!
        }
        // reset the data timeout
        if (reqTime+1000 < Util::bootMS()){
          if (progressCallback && !progressCallback()) {
            WARN_MSG("Download aborted by callback");
            clean();
            return false;
          }
          if (getSocket().dataDown() > lastOff + 25600){
            reqTime = Util::bootMS();
            lastOff = getSocket().dataDown();
          }
        }
      }

      if (getSocket()){
        FAIL_MSG("Timeout while retrieving %s (%zu/%" PRIu32 ")", link.getUrl().c_str(), loop, retryCount);
      }else{
        if (loop > 1){
          INFO_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")", link.getUrl().c_str(), loop, retryCount);
        }else{
          MEDIUM_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")", link.getUrl().c_str(), loop, retryCount);
        }
      }
      clean();
      Util::sleep(100); // wait a bit before retrying
    }
    FAIL_MSG("Could not retrieve %s", link.getUrl().c_str());
    return false;
  }

  bool Downloader::getRangeNonBlocking(const HTTP::URL & link, size_t byteStart, size_t byteEnd) {
    char tmp[32];
    if (byteEnd <= 0){// get range from byteStart til eof
      sprintf(tmp, "bytes=%zu-", byteStart);
    }else{
      sprintf(tmp, "bytes=%zu-%zu", byteStart, byteEnd - 1);
    }
    extraHeaders.erase("Range");
    setHeader("Range", tmp);
    if (!canRequest(link)){return false;}
    nbLink = link;
    nbMaxRecursiveDepth = 6;
    nbLoop = retryCount + 1; // max 5 attempts
    isComplete = false;
    prepareRequest(nbLink, "", getSocket());
    H.sendRequest(getSocket());
    H.Clean();
    nbReqTime = Util::bootSecs();
    nbLastOff = getSocket().dataDown();
    return true;
  }

  bool Downloader::getRange(const HTTP::URL &link, size_t byteStart, size_t byteEnd, Util::DataCallback &cb){
    char tmp[32];
    if (byteEnd <= 0){// get range from byteStart til eof
      sprintf(tmp, "bytes=%zu-", byteStart);
    }else{
      sprintf(tmp, "bytes=%zu-%zu", byteStart, byteEnd - 1);
    }
    setHeader("Range", tmp);
    return get(link, "GET", 6, cb);
  }

  /// Downloads the given URL into 'H', returns true on success.
  /// Makes at most 5 attempts, and will wait no longer than 5 seconds without receiving data.
  bool Downloader::get(const HTTP::URL & link, const std::string & method, uint8_t maxRecursiveDepth, Util::DataCallback & cb) {
    if (&cb == &Util::defaultDataCallback) {
      return get(link, [&]() { return H.body.size(); }, [&](const char *ptr, size_t len) { H.body.append(ptr, len); }, method, maxRecursiveDepth);
    } else {
      return get(link, [&cb]() { return cb.getDataCallbackPos(); },
                 [&cb](const char *ptr, size_t len) { cb.dataCallback(ptr, len); }, method, maxRecursiveDepth);
    }
  }

  bool Downloader::get(const HTTP::URL & link, std::function<size_t()> resumePos,
                       std::function<void(const char *, size_t)> onData, const std::string & method, uint8_t maxRecursiveDepth) {
    if (!getNonBlocking(link, maxRecursiveDepth, method)) { return false; }

    bool wasBlocking = getSocket().isBlocking();
    nbBlocking = true;
    getSocket().setBlocking(true);
    while (!continueNonBlocking(resumePos, onData)) {}
    getSocket().setBlocking(wasBlocking);

    if (isComplete) { return true; }

    FAIL_MSG("Could not retrieve %s", link.getUrl().c_str());
    return false;
  }

  /// Downloads the given URL into 'H', returns true on success.
  void Downloader::getEventLooped(Event::Loop & E, const HTTP::URL & link, uint8_t maxRecursiveDepth,
                                  std::function<void()> success, std::function<void()> failure,
                                  std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData) {
    if (!getNonBlocking(link, maxRecursiveDepth)) {
      failure();
      return;
    }
    evSuccess = success;
    evFailure = failure;
    if (resumePos && onData) {
      evResumePos = resumePos;
      evOnData = onData;
    } else {
      evResumePos = [this]() { return H.body.size(); };
      evOnData = [this](const char *ptr, size_t len) { H.body.append(ptr, len); };
    }
    evLoop = &E;
    evTimerNo = E.addInterval([this]() {
      continueEventLooped();
      return evLoop ? 250 : 0;
    }, 250);
    evSockNo = getSocket().getSocket();
    if (evSockNo != -1) {
      E.remove(evSockNo);
      E.addSocket(evSockNo, [this](void *) { continueEventLooped(); }, 0);
    }
  }

  void Downloader::continueEventLooped() {
    if (continueNonBlocking(evResumePos, evOnData)) {
      if (isComplete) {
        evSuccess();
      } else {
        evFailure();
      }
      resetEventVars();
      return;
    }
    int newSock = getSocket().getSocket();
    if (newSock != evSockNo) {
      if (evSockNo != -1) {
        evLoop->remove(evSockNo);
        evSockNo = -1;
      }
      evSockNo = newSock;
      if (evSockNo != -1) {
        evLoop->addSocket(evSockNo, [this](void *) { continueEventLooped(); }, 0);
      }
    }
  }

  void Downloader::resetEventVars() {
    if (evLoop) {
      if (evSockNo != -1) { evLoop->remove(evSockNo); }
      if (evTimerNo != -1) { evLoop->removeInterval(evTimerNo); }
    }
    evLoop = 0;
    evSuccess = 0;
    evFailure = 0;
    evSockNo = -1;
    evTimerNo = -1;
  }

  // prepare a request to be handled in a nonblocking fashion by the continueNonbBocking()
  bool Downloader::getNonBlocking(const HTTP::URL &link, uint8_t maxRecursiveDepth, const std::string & method){
    if (!canRequest(link)){return false;}
    nbLink = link;
    nbMaxRecursiveDepth = maxRecursiveDepth;
    nbLoop = retryCount + 1; // max 5 attempts
    isComplete = false;
    extraHeaders.erase("Range");
    prepareRequest(nbLink, method, getSocket());
    H.sendRequest(getSocket());
    H.Clean();
    nbReqTime = Util::bootSecs();
    nbLastOff = getSocket().dataDown();
    return true;
  }

  const HTTP::URL &Downloader::lastURL(){return nbLink;}

  // continue handling a request, originally set up by the getNonBlocking() function
  // returns true if the request is complete
  bool Downloader::continueNonBlocking(std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData) {
    while (true){
      if (!getSocket() && !isComplete){
        if (nbLoop < 2){
          FAIL_MSG("Exceeded retry limit while retrieving %s (%zu/%" PRIu32 ")", nbLink.getUrl().c_str(),
                   retryCount - nbLoop + 1, retryCount);
          return true;
        }
        nbLoop--;
        if (nbLoop == retryCount){
          MEDIUM_MSG("Retrieving %s (%zu/%" PRIu32 ")", nbLink.getUrl().c_str(),
                     retryCount - nbLoop + 1, retryCount);
        }else{
          if (retryCount - nbLoop + 1 > 2){
            INFO_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")",
                     nbLink.getUrl().c_str(), retryCount - nbLoop + 1, retryCount);
          }else{
            MEDIUM_MSG("Lost connection while retrieving %s (%zu/%" PRIu32 ")",
                       nbLink.getUrl().c_str(), retryCount - nbLoop + 1, retryCount);
          }
        }

        if (H.hasHeader("Accept-Ranges") && getHeader("Accept-Ranges").size() > 0){
          getRangeNonBlocking(nbLink, resumePos(), 0);
          continue;
        }else{
          prepareRequest(nbLink, "", getSocket());
          H.sendRequest(getSocket());
          H.Clean();
        }

        nbReqTime = Util::bootSecs();
        nbLastOff = getSocket().dataDown();
      }

      // No data? Return false to indicate retry later.
      if (!getSocket().spool() && getSocket()){
        if (progressCallback && !progressCallback()) {
          WARN_MSG("Download aborted by callback");
          return true;
        }
        if (Util::bootSecs() >= nbReqTime + dataTimeout){
          FAIL_MSG("Timeout while retrieving %s (%zu/%" PRIu32 ")", nbLink.getUrl().c_str(),
                   retryCount - nbLoop + 1, retryCount);
          getSocket().close();
          return false; // Retry on next attempt
        }
        return false;
      }

      // Reset the data timeout
      if (nbReqTime != Util::bootSecs()){
        if (progressCallback && !progressCallback()) {
          WARN_MSG("Download aborted by callback");
          return true;
        }
        if (getSocket().dataDown() > nbLastOff + 25600){
          nbReqTime = Util::bootSecs();
          nbLastOff = getSocket().dataDown();
        }
      }

      //Attempt to parse the data we received
      if (H.Read(getSocket(), onData)) {
        if (shouldContinue()){
          if (nbMaxRecursiveDepth == 0){
            FAIL_MSG("Maximum recursion depth reached");
            return true;
          }
          if (!canContinue(nbLink)){return false;}
          --nbMaxRecursiveDepth;
          if (getStatusCode() >= 300 && getStatusCode() < 400){
            nbLink = nbLink.link(getHeader("Location"));
          }
          prepareRequest(nbLink, "", getSocket());
          H.sendRequest(getSocket());
          H.Clean();
          return false;
        }

        isComplete = true; // Success
        return true;
      }
      return false;
    }
  }

  bool Downloader::post(const HTTP::URL &link, const std::string &payload, bool sync, uint8_t maxRecursiveDepth){
    return post(link, payload.data(), payload.size(), sync, maxRecursiveDepth);
  }

  bool Downloader::post(const HTTP::URL &link, const void *payload, const size_t payloadLen,
                        bool sync, uint8_t maxRecursiveDepth){
    if (!canRequest(link)){return false;}
    size_t loop = 0;
    while (++loop <= retryCount){// loop while we are unsuccessful
      MEDIUM_MSG("Posting to %s (%zu/%" PRIu32 ")", link.getUrl().c_str(), loop, retryCount);
      uint64_t prerequest = Util::getMicros();
      char attemptNo[11];
      snprintf(attemptNo, 11, "%zu", loop);
      setHeader("X-Attempt", attemptNo);
      prepareRequest(link, "POST", getSocket());
      H.sendRequest(getSocket(), 0, payloadLen);
      H.Clean();
      Socket::Connection & s = getSocket();
      if (payloadLen && payload){
        unsigned int payOff = 0;
        uint64_t bodyActive = Util::bootMS();
        unsigned int lastOff = 0;
        bool wasBlocking = s.isBlocking();
        s.setBlocking(false);
        while (s && payOff < payloadLen){
          unsigned int bytes = s.iwrite((char*)payload+payOff, payloadLen-payOff);
          payOff += bytes;
          if (!bytes){
            Util::sleep(100);
          }else{
            if (payOff > lastOff + 25600){
              bodyActive = Util::bootMS();
              lastOff = payOff;
            }
          }
          if (Util::bootMS() >= bodyActive + dataTimeout*1000){
            uint64_t postrequest = Util::getMicros();
            FAIL_MSG("Timeout during sending of POST body after %u bytes and %.2fms!", payOff, (postrequest-prerequest)/1000.0);
            s.close();
          }
        }
        s.setBlocking(wasBlocking);
      }
      if (!s){continue;}
      uint64_t postrequest = Util::getMicros();
      uint64_t preresponse = 0;
      // Not synced? Ignore the response and immediately return true.
      if (!sync){
        VERYHIGH_MSG("Post to %s completed in %.2f ms", link.getUrl().c_str(), (postrequest-prerequest)/1000.0);
        return true;
      }
      uint64_t reqTime = Util::bootMS();
      uint64_t lastOff = getSocket().dataDown();
      while (s && Util::bootMS() < reqTime + dataTimeout*1000){
        // No data? Wait for a second or so.
        if (!s.spool()){
          if (progressCallback && !progressCallback()) {
            WARN_MSG("Download aborted by callback");
            s.close();
            return false;
          }
          Util::sleep(25);
          continue;
        }
        if (!preresponse){preresponse = Util::getMicros();}
        // Data! Check if we can parse it...
        if (H.Read(s)){
          uint64_t postresponse = Util::getMicros();
          HIGH_MSG("Post to %s completed in %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)", link.getUrl().c_str(), (postresponse-prerequest)/1000.0, (postrequest-prerequest)/1000.0, (preresponse-postrequest)/1000.0, (postresponse-preresponse)/1000.0);
          if (shouldContinue()){
            if (maxRecursiveDepth == 0){
              FAIL_MSG("Maximum recursion depth reached");
              return false;
            }
            if (!canContinue(link)){return false;}
            if (getStatusCode() >= 300 && getStatusCode() < 400){
              return post(link.link(getHeader("Location")), payload, payloadLen, sync, --maxRecursiveDepth);
            }else{
              return post(link, payload, payloadLen, sync, --maxRecursiveDepth);
            }
          }
          return true; // Success!
        }
        // reset the data timeout
        if (reqTime+1000 < Util::bootMS()){
          if (progressCallback && !progressCallback()) {
            uint64_t postresponse = Util::getMicros();
            WARN_MSG("Post to %s aborted by callback after %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)",
                     link.getUrl().c_str(), (postresponse - prerequest) / 1000.0, (postrequest - prerequest) / 1000.0,
                     (preresponse - postrequest) / 1000.0, (postresponse - preresponse) / 1000.0);
            s.close();
            return false;
          }
          if (s.dataDown() > lastOff + 25600){
            reqTime = Util::bootMS();
            lastOff = s.dataDown();
          }
        }
      }
      if (!preresponse){preresponse = Util::getMicros();}
      if (s){
        uint64_t postresponse = Util::getMicros();
        FAIL_MSG("Post to %s timed out after %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)", link.getUrl().c_str(), (postresponse-prerequest)/1000.0, (postrequest-prerequest)/1000.0, (preresponse-postrequest)/1000.0, (postresponse-preresponse)/1000.0);
        s.close();
        continue;
      }
      uint64_t postresponse = Util::getMicros();
      WARN_MSG("Post to %s failed after %.2f ms (%.2f ms upload, %.2f ms wait, %.2f ms download)", link.getUrl().c_str(), (postresponse-prerequest)/1000.0, (postrequest-prerequest)/1000.0, (preresponse-postrequest)/1000.0, (postresponse-preresponse)/1000.0);
      Util::sleep(100); // wait a bit before retrying
    }
    return false;
  }

  bool Downloader::startPut(const HTTP::URL & link, Socket::Connection & conn, uint8_t maxRecursiveDepth) {
    if (!canRequest(link)) { return false; }
    nbBlocking = true;
    size_t loop = 0;
    while (++loop <= retryCount) { // loop while we are unsuccessful
      MEDIUM_MSG("PUTting to %s (%zu/%" PRIu32 ")", link.getUrl().c_str(), loop, retryCount);
      setHeader("X-Attempt", std::to_string(loop));
      prepareRequest(link, "PUT", conn);
      if (!conn) { continue; } // No connection? Retry up to retryCount times.
      conn.setChunkedMode(false);
      conn.setBlocking(false);
      H.SetHeader("Expect", "100-continue");
      H.SetHeader("Transfer-Encoding", "chunked");
      H.sendRequest(conn);
      H.Clean();
      conn.setChunkedMode(true);
      auto ev = std::make_shared<Event::Loop>();
      ev->addSocket(1, conn);
      ev->addSendSocket(conn);
      std::weak_ptr<Event::Loop> evRef = ev;
      conn.onClose([evRef](int fd) {
        if (auto ev = evRef.lock()) { ev->remove(fd); }
      });
      uint64_t now = Util::bootMS();
      uint64_t deadLine = now + 5000;
      while (true) {
        bool atLeastOnce = true;
        while (conn.spool() || atLeastOnce) {
          atLeastOnce = false;
          while (conn.Received().get().size() && *(conn.Received().get().rbegin()) != '\n') {
            if (conn.Received().size() <= 1) { break; }
            // make a copy of the first part
            std::string tmp = conn.Received().get();
            // clear the first part, wiping it from the partlist
            conn.Received().get().clear();
            conn.Received().size();
            // take the now first (was second) part, insert the stored part in front of it
            conn.Received().get().insert(0, tmp);
          }
          if (conn.Received().get().size() && *(conn.Received().get().rbegin()) == '\n') {
            std::string line = conn.Received().get();
            line.erase(line.find_first_of("\r\n"));
            size_t sp1 = line.find(' ');
            size_t sp2 = line.find(' ', sp1 + 1);
            if (sp1 != std::string::npos && sp2 != std::string::npos && line.substr(sp1 + 1, sp2 - sp1 - 1) == "100") {
              INFO_MSG("Server approved PUT request for %s: %s", link.getUrl().c_str(), line.c_str() + sp2 + 1);
              conn.Received().clear();
              conn.setBlocking(true);
              return true;
            }
            INFO_MSG("Server denied PUT request for %s: %s", link.getUrl().c_str(), line.c_str());
            conn.close();
            return false;
          }
        }
        now = Util::bootMS();
        if (now >= deadLine || !conn) {
          WARN_MSG("No response to PUT request from server for %s", link.getUrl().c_str());
          conn.close();
          return false;
        }
        ev->await(std::min(deadLine - now, (uint64_t)1000));
      }
    }
    return false;
  }

  bool Downloader::canRequest(const HTTP::URL &link){
    if (!link.host.size()){return false;}
    if (link.protocol != "http" && link.protocol != "https" && link.protocol != "ws" && link.protocol != "wss"){
      FAIL_MSG("Protocol not supported: %s", link.protocol.c_str());
      return false;
    }
#ifndef SSL
    if (link.protocol == "https" || link.protocol == "wss"){
      FAIL_MSG("Protocol not supported: %s", link.protocol.c_str());
      return false;
    }
#endif
    return true;
  }

  bool Downloader::shouldContinue(){
    if (H.hasHeader("Set-Cookie")){
      std::string cookie = H.GetHeader("Set-Cookie");
      setHeader("Cookie", cookie.substr(0, cookie.find(';')));
    }
    uint32_t sCode = getStatusCode();
    if (sCode == 401 || sCode == 407 || (sCode >= 300 && sCode < 400)){return true;}
    return false;
  }

  const std::string & Downloader::getCookie() const {
    if (!extraHeaders.count("Cookie")) { return emptyString; }
    return extraHeaders.at("Cookie");
  }

  bool Downloader::canContinue(const HTTP::URL &link){
    if (getStatusCode() == 401){
      // retry with authentication
      if (H.hasHeader("WWW-Authenticate")){authStr = H.GetHeader("WWW-Authenticate");}
      if (H.hasHeader("Www-Authenticate")){authStr = H.GetHeader("Www-Authenticate");}
      if (!authStr.size()){
        FAIL_MSG("Authentication required but no WWW-Authenticate header present");
        return false;
      }
      if (!link.user.size() && !link.pass.size()){
        FAIL_MSG("Authentication required but not included in URL");
        return false;
      }
      INFO_MSG("Authenticating...");
      return true;
    }
    if (getStatusCode() == 407){
      // retry with authentication
      if (H.hasHeader("Proxy-Authenticate")){proxyAuthStr = H.GetHeader("Proxy-Authenticate");}
      if (!proxyAuthStr.size()){
        FAIL_MSG("Proxy authentication required but no Proxy-Authenticate header present");
        return false;
      }
      if (!proxyUrl.user.size() && !proxyUrl.pass.size()){
        FAIL_MSG("Proxy authentication required but not included in URL");
        return false;
      }
      INFO_MSG("Authenticating proxy...");
      return true;
    }
    if (getStatusCode() >= 300 && getStatusCode() < 400){
      // follow redirect
      std::string location = getHeader("Location");
      if (!location.size()){return false;}
      INFO_MSG("Following redirect to %s", location.c_str());
      return true;
    }
    return false;
  }

}// namespace HTTP
