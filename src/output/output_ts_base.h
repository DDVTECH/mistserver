#include "output.h"
#include "output_http.h"
#include <mist/defines.h>
#include <mist/mp4_generic.h>
#include <mist/ts_packet.h>

#ifndef TS_BASECLASS
#define TS_BASECLASS Output
#endif

namespace Mist{

  class TSOutput : public TS_BASECLASS{
  public:
    TSOutput(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa);
    virtual ~TSOutput(){};
    virtual void sendNext();
    virtual void sendTS(const char *tsData, size_t len = 188){};
    void fillPacket(char const *data, size_t dataLen, bool &firstPack, bool video, bool keyframe,
                    size_t pkgPid, uint16_t &contPkg);
    virtual void sendHeader(){
      sentHeader = true;
      packCounter = 0;
    }
    size_t pidMapper(const DTSC::Meta & M, size_t idx);

  protected:
    std::map<size_t, size_t> pidMap;
    virtual bool inlineRestartCapable() const{return true;}
    std::map<size_t, bool> first;
    std::map<size_t, uint16_t> contCounters;
    uint16_t contPAT{0};
    uint16_t contPMT{0};
    uint16_t contSDT{0};
    uint16_t aacSampleAlignment{0xFFFF};
    size_t packCounter; ///\todo update constructors?
    TS::Packet packData;
    uint64_t sendRepeatingHeaders; ///< Amount of ms between PAT/PMT. Zero means do not repeat.
    uint64_t lastHeaderTime;       ///< Timestamp last PAT/PMT were sent.
    uint64_t ts_from;              ///< Starting time to subtract from timestamps
  };
}// namespace Mist
