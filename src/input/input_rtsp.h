#include "input.h"
#include <mist/dtsc.h>
#include <mist/http_parser.h>
#include <mist/nal.h>
#include <mist/rtp.h>
#include <mist/sdp.h>
#include <mist/url.h>
#include <string>

namespace Mist{
  /// This class contains all functions needed to implement TS Input
  class InputRTSP : public Input{
  public:
    InputRTSP(Util::Config *cfg);
    bool needsLock(){return false;}
    void incoming(const DTSC::Packet &pkt);
    void incomingRTP(const uint64_t track, const RTP::Packet &p);

    virtual std::string getConnectedBinHost(){
      if (tcpCon){return tcpCon.getBinHost();}
      return Input::getConnectedBinHost();
    }

  protected:
    // Private Functions
    void doTimers();
    bool checkArguments();
    bool needHeader(){return false;}
    bool openStreamSource();
    void closeStreamSource();
    void parseStreamHeader();
    void sendCommand(const std::string &cmd, const std::string &cUrl, const std::string &body,
                     const std::map<std::string, std::string> *extraHeaders = 0, bool reAuth = true);
    bool parsePacket(bool mustHave = false);
    void getNext(size_t idx = INVALID_TRACK_ID);
    bool convertReady();
    bool handleUDP();
    void streamMainLoop();
    Socket::Connection tcpCon;
    HTTP::Parser sndH, recH;
    HTTP::URL url;
    std::string baseUrl;
    std::string username, password, authRequest;
    uint64_t cSeq;
    SDP::State sdpState;
    bool seenSDP;
    bool transportSet;
    bool TCPmode;
    bool needAuth;
    std::string session;
    bool setPacketOffset;
    int64_t packetOffset;

    uint64_t startTime;
    uint64_t lastPing;
    uint64_t lastSecs;

    std::string lastRequestedSetup;

    // When converting keep a queue of received packets and some stats
    std::map<size_t, std::deque<DTSC::Packet>> convertQueue; ///< Per track index, released in time order
    uint64_t lastReceive{0};
    uint64_t convertStart{0};
    bool flushed{false};
  };
}// namespace Mist

typedef Mist::InputRTSP mistIn;
