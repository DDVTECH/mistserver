#include "output_http.h"

namespace Mist{
  class OutSRT : public HTTPOutput{
  public:
    OutSRT(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
    ~OutSRT();
    static void init(Util::Config *cfg, JSON::Value & capa);
    void onHTTP();
    void sendNext();
    void sendHeader();

  private:
    virtual bool inlineRestartCapable() const { return true; }
    bool isFileTarget() { return isRecording(); }

  protected:
    bool webVTT;
    size_t lastNum;
    uint32_t filter_from;
    uint32_t filter_to;
    uint32_t index;
  };
}// namespace Mist

typedef Mist::OutSRT mistOut;
