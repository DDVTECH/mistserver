#pragma once
#include "socket.h"
#include "url.h"

#include <map>
#include <srt/srt.h>
#include <string>
#include <vector>

typedef std::map<std::string, int> SockOptVals;
typedef std::map<std::string, std::string> paramList;

namespace Socket{
  std::string interpretSRTMode(const HTTP::URL &u);
  sockaddr_in createInetAddr(const std::string &_host, int _port);

  namespace SRT{
    extern bool isInited;
    bool libraryInit();
    bool libraryCleanup();

    // By absence of class enum (c++11), moved enums to a separate namespace
    namespace SockOpt{
      enum Type{STRING = 0, INT, INT64, BOOL, ENUM};
      enum Binding{PRE = 0, POST};
    }// namespace SockOpt

    std::string configureSocketLoop(SRTSOCKET _sock, const paramList & _params, SRT::SockOpt::Binding _binding);

  }// namespace SRT

  //Advance declaration so we can make it a friend of SRTConnection
  class SRTServer;

  class SRTConnection{
    friend class SRTServer;
  public:
    SRTConnection();
    // copy/assignment constructors
    SRTConnection(const SRTConnection &rhs);
    SRTConnection &operator=(const SRTConnection &rhs);
    SRTConnection(SRTSOCKET alreadyConnected);
    SRTConnection(const std::string &_host, int _port, const std::string &_direction = "input",
                  const paramList &_params = paramList());
    SRTConnection(Socket::UDPConnection & _udpsocket, const std::string &_direction, const paramList &_params);

    void connect(const std::string &_host, int _port, const std::string &_direction = "input",
                 const paramList &_params = paramList());
    void connect(const Socket::Address & addr, const std::string & _direction = "input", const paramList & _params = paramList());
    void close();
    bool connected() const;
    bool rejected() const{return rejectReason;}
    operator bool() const{return connected();}
    const char * getStateStr();

    void setBlocking(bool blocking); ///< Set this socket to be blocking (true) or nonblocking (false).
    bool isBlocking(); ///< Check if this socket is blocking (true) or nonblocking (false).

    bool readable();
    size_t RecvNow();
    size_t Recv();
    char recvbuf[5000]; ///< Buffer where received data is stored in

    void SendNow(const std::string &data);
    void SendNow(const char *data, size_t len);
    bool flush(uint64_t maxWaitMs); ///< Waits up to maxWaitMs until the receiver has everything

    SRTSOCKET getSocket(){return sock;}

    int postConfigureSocket();

    std::string getStreamName();

    unsigned int connTime();
    uint64_t dataUp();
    uint64_t dataDown();
    uint64_t packetCount();
    uint64_t packetLostCount();
    uint64_t packetRetransmitCount();
    uint64_t packetRecoverCount();
    uint16_t RTT();
    uint16_t Latency();

    std::string direction;

    Socket::Address remoteaddr;
    std::string getBinHost();
    paramList params;

  private:
    SRTSOCKET sock;
    bool open();
    int eid;
    CBytePerfMon performanceMonitor;

    std::string host;
    int32_t prev_pktseq;
    uint64_t lastGood;
    bool timedOut;
    bool closedByRemote{false};
    void *ptrs[3]; ///< For srt_listen_callback

    uint32_t chunkTransmitSize;

    // From parameter parsing
    std::string adapter;
    std::string modeName;
    int timeout;
    int rejectReason;
    bool tsbpdMode;

    void initializeEmpty();
    void handleConnectionParameters(const std::string &_host, const paramList &_params);
    int preConfigureSocket();

    bool blocking;
  };

  /// This class is for easily setting up a listening SRT socket
  class SRTServer{
  public:
    SRTServer();
    SRTServer(int existingSock);
    SRTServer(int port, std::string hostname, std::map<std::string, std::string> params, bool nonblock = false, const std::string &_direction = "input");
    SRTConnection accept(bool nonblock = false, const std::string &direction = "input");
    void setBlocking(bool blocking);
    bool connected() const;
    bool isBlocking();
    void close();
    int getSocket();

  private:
    SRTConnection conn;
    std::string direction;
  };

  struct OptionValue{
    std::string s;
    int i;
    int64_t l;
    bool b;

    const void *value;
    size_t size;
  };

  class SocketOption{
  public:
    SocketOption(const std::string &_name, int _protocol, int _symbol, SRT::SockOpt::Binding _binding,
                 SRT::SockOpt::Type _type, const SockOptVals &_values = SockOptVals())
        : name(_name), protocol(_protocol), symbol(_symbol), binding(_binding), type(_type),
          valmap(_values){};

    std::string name;
    int protocol;
    int symbol;
    SRT::SockOpt::Binding binding;
    SRT::SockOpt::Type type;
    SockOptVals valmap;
    bool apply(int socket, const std::string &value, bool isSrtOpt = true);
    static int setSo(int socket, int protocol, int symbol, const void *data, size_t size, bool isSrtOpt = true);
    bool extract(const std::string &v, OptionValue &val, SRT::SockOpt::Type asType);
  };

  std::vector<SocketOption> srtOptions();
}// namespace Socket
