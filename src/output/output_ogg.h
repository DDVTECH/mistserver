#include "output_http.h"
#include <mist/ogg.h>

namespace Mist{
  class OutOGG : public HTTPOutput{
  public:
    OutOGG(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
    ~OutOGG();
    static void init(Util::Config *cfg, JSON::Value & capa);
    virtual void respondHTTP(const HTTP::Parser & req, bool headersOnly);
    void sendNext();
    void sendHeader();
    bool onFinish();
    bool parseInit(const std::string &initData, std::deque<std::string> &output);

  protected:
    std::map<size_t, OGG::Page> pageBuffer; // OGG specific variables
  };
}// namespace Mist

typedef Mist::OutOGG mistOut;
