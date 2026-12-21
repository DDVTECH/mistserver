#pragma once
#include "input.h"

#include <mist/dtsc.h>

#include <fstream>
#include <iostream>

namespace Mist{

  class InputSubRip : public Input{
  public:
    InputSubRip(Util::Config *cfg);

  protected:
    std::ifstream fileSource;
    std::istream *source;

    bool checkArguments();
    bool readHeader();
    bool preRun();
    void getNext(size_t idx = INVALID_TRACK_ID);
    void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID);
    bool openStreamSource() { return isPiped || Input::openStreamSource(); }
    void parseStreamHeader();
    bool vtt;
    bool isPiped;

    FILE *inFile;
  };

}// namespace Mist

typedef Mist::InputSubRip mistIn;
