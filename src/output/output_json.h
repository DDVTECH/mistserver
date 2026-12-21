#include "output_http.h"
#include <mist/websocket.h>

namespace Mist{
  class OutJSON : public HTTPOutput{
  public:
    OutJSON(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
    static void init(Util::Config *cfg, JSON::Value & capa);
    void onHTTP();
    void onIdle();
    virtual void onWebsocketFrame();
    virtual void onWebsocketConnect();
    virtual void preWebsocketConnect();
    bool bufferData(const char *ptr, size_t len);
    bool onFinish();
    void onFail(const std::string &msg, bool critical = false);
    void sendNext();
    void sendHeader();
    bool doesWebsockets(){return true;}

  protected:
    JSON::Value lastVal;
    std::string lastOutData;
    uint64_t lastOutTime;
    uint64_t lastSendTime;
    bool keepReselecting;
    std::string jsonp;
    std::string pushPass;
    uint64_t pushTrack;
    int64_t bootMsOffset;
    bool dupcheck;
    std::set<std::string> nodup;
    bool first;
    bool noReceive;
    bool recursive{false};
  };
}// namespace Mist

typedef Mist::OutJSON mistOut;
