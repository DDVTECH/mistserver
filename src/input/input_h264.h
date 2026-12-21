#include "input.h"

#include <mist/dtsc.h>
#include <mist/h264.h>
#include <mist/procs.h>

#include <deque>

namespace Mist{
  class InputH264 : public Input{
  public:
    InputH264(Util::Config *cfg);

  protected:
    virtual bool needHeader(){return false;}
    bool checkArguments() { return true; }
    void getNext(size_t idx = INVALID_TRACK_ID);
    Socket::Connection myConn;
    Util::ResizeablePointer ppsInfo;
    Util::ResizeablePointer spsInfo;
    uint64_t frameCount;
    // Empty defaults
    bool openStreamSource();
    void closeStreamSource();
    void parseStreamHeader();
    void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID){}
    bool needsLock() {
      // We only need a lock if we are directly responsible for a file-based stream.
      // Exec/stdin inputs stream live data into a buffer and need no lock.
      const std::string & input = config->getString("input");
      return input != "-" && input.substr(0, 10) != "h264-exec:";
    }
    uint64_t startTime;
    pid_t inputProcess{0};
    FILE *inFile{0};
    bool sourceEOF{false};
    Util::ResizeablePointer lastNAL;
    std::deque<Util::ResizeablePointer> prefixNALs; ///< Non-frame NALs waiting for the next frame
    bool prefixKey{false};
    bool framePending{false};
    uint32_t waitsSinceData;
    h264::SPSMeta spsMeta; ///< Parsed SPS fields needed for slice header parsing
    bool spsParsed{false};
    uint64_t reorderDelay{0}; ///< Frames of delay between decode and presentation order
    uint64_t gopStartFrame{0}; ///< Decode index of the last IDR frame
    int64_t prevPocMsb{0};
    uint64_t prevPocLsb{0};
    bool warnedReorder{false};
    int64_t frameOffset(const char *nal, size_t len, bool isIDR);
    size_t tNumber;
  };
}// namespace Mist

typedef Mist::InputH264 mistIn;
