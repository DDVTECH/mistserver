#include "input.h"

#include <mist/dtsc.h>
#include <mist/flv_tag.h>

#include <deque>

namespace Mist{
  class InputFLV : public Input{
  public:
    InputFLV(Util::Config *cfg);
    ~InputFLV();

  protected:
    // Private Functions
    bool checkArguments();
    bool preRun();
    bool readHeader();
    void getNext(size_t idx = INVALID_TRACK_ID);
    void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID);
    bool keepRunning(bool updateActCtr = true);
    void parseStreamHeader();
    FLV::Tag tmpTag;
    AMF::Object amfStorage;
    std::deque<FLV::Tag> pendingTags;
    uint64_t lastModTime;
    FILE *inFile;
  };
}// namespace Mist

typedef Mist::InputFLV mistIn;
