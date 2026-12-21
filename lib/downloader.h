#include "ev.h"
#include "http_parser.h"
#include "socket.h"
#include "url.h"
#include "util.h"

#include <functional>

namespace HTTP{
  class Downloader{
  public:
    Downloader();
    ~Downloader();
    std::string &data();
    const std::string &const_data() const;
    void prepareRequest(const HTTP::URL & link, const std::string & method, Socket::Connection & conn);
    bool get(const std::string &link, Util::DataCallback &cb = Util::defaultDataCallback);
    bool get(const HTTP::URL & link, const std::string & method = "GET", uint8_t maxRecursiveDepth = 6,
             Util::DataCallback & cb = Util::defaultDataCallback);
    bool get(const HTTP::URL & link, std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData,
             const std::string & method = "GET", uint8_t maxRecursiveDepth = 6);
    bool head(const HTTP::URL &link, uint8_t maxRecursiveDepth = 6);
    bool getRange(const HTTP::URL &link, size_t byteStart, size_t byteEnd,
                  Util::DataCallback &cb = Util::defaultDataCallback);
    bool getRangeNonBlocking(const HTTP::URL & link, size_t byteStart, size_t byteEnd);
    bool post(const HTTP::URL &link, const void *payload, const size_t payloadLen, bool sync = true,
              uint8_t maxRecursiveDepth = 6);
    bool post(const HTTP::URL &link, const std::string &payload, bool sync = true,
              uint8_t maxRecursiveDepth = 6);

    bool startPut(const HTTP::URL & link, Socket::Connection & conn, uint8_t maxRecursiveDepth = 6);

    bool getNonBlocking(const HTTP::URL &link, uint8_t maxRecursiveDepth = 6, const std::string & method = "GET");
    bool continueNonBlocking(std::function<size_t()> resumePos, std::function<void(const char *, size_t)> onData);

    void getEventLooped(Event::Loop & E, const HTTP::URL & link, uint8_t maxRecursiveDepth,
                        std::function<void()> success, std::function<void()> failure,
                        std::function<size_t()> resumePos = 0, std::function<void(const char *, size_t)> onData = 0);
    bool isEventLooping() { return evLoop; }

    std::string getHeader(const std::string &headerName);
    const std::string & getCookie() const;
    std::string &getStatusText();
    uint32_t getStatusCode();
    bool isOk();           ///< True if the request was successful.
    bool shouldContinue(); ///< True if the request should be followed-up with another. E.g.
                           ///< redirect or authenticate.
    bool canContinue(const HTTP::URL &link); ///< True if the request is able to continue, false if
                                             ///< there is a state error or some such.
    std::function<bool()> progressCallback; ///< Called every time the socket stalls, up to 4X per second.
    void setHeader(const std::string &name, const std::string &val);
    void clearHeaders();
    bool canRequest(const HTTP::URL &link);
    bool completed() const{return isComplete;}
    Parser &getHTTP();
    Socket::Connection &getSocket();
    const Socket::Connection &getSocket() const;
    void clean();
    void setSocket(Socket::Connection * socketPtr);
    uint32_t retryCount{5};
    uint32_t dataTimeout{5};
    bool isProxied() const;
    const HTTP::URL &lastURL();

  private:
    bool isComplete{false};
    std::map<std::string, std::string> extraHeaders; ///< Holds extra headers to sent with request
    std::string connectedHost;                       ///< Currently connected host name
    uint32_t connectedPort{0}; ///< Currently connected port number
    Parser H;                                        ///< HTTP parser for downloader
    Socket::Connection S;                            ///< TCP socket for downloader
    Socket::Connection *sPtr{0}; ///< TCP socket override, when wanting to use an external socket
    bool ssl{false}; ///< True if ssl is currently in use.
    std::string authStr;      ///< Most recently seen WWW-Authenticate request
    std::string proxyAuthStr; ///< Most recently seen Proxy-Authenticate request
    bool proxied{false}; ///< True if proxy server is configured.
    HTTP::URL proxyUrl;       ///< Set to the URL of the configured proxy.
    size_t nbLoop{0};
    bool nbBlocking{false};
    HTTP::URL nbLink;
    uint8_t nbMaxRecursiveDepth{0};
    uint64_t nbReqTime{0};
    uint64_t nbLastOff{0};

    // For event-looped downloading
    void continueEventLooped();
    Event::Loop *evLoop{0};
    int evSockNo{-1};
    size_t evTimerNo{-1UL};
    std::function<void()> evSuccess;
    std::function<void()> evFailure;
    std::function<size_t()> evResumePos;
    std::function<void(const char *, size_t)> evOnData;
    void resetEventVars();
  };

}// namespace HTTP
