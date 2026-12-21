#include "../input/input.h"

#include <mist/defines.h>
#include <mist/json.h>

namespace Mist{
  extern bool getFirst;
  extern bool sendFirst;

  extern uint64_t packetTimeDiff;
  extern uint64_t sendPacketTime;
  extern JSON::Value opt; /// Options

  class ProcAV{
  public:
    ProcAV(){};
    bool CheckConfig();
    void Run();
  };

}// namespace Mist
