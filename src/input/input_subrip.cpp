#include "input_subrip.h"

namespace Mist{

  InputSubRip::InputSubRip(Util::Config *cfg) : Input(cfg){
    vtt = false;
    isPiped = false;
    capa["name"] = "SubRip";
    capa["decs"] =
        "This input allows streaming of SubRip (SRT and WebVTT) subtitle files as Video on Demand.";
    capa["source_match"].append("/*.srt");
    capa["source_match"].append("/*.vtt");
    capa["source_prefill"] = "/";
#if defined(__CYGWIN__)
    capa["source_syntax"] = "/cygdrive/[DRIVE/path/to/][file_name]";
#else
    capa["source_syntax"] = "/[path/to/][file_name]";
#endif 
    capa["priority"] = 9;
    capa["codecs"]["subtitle"].append("subtitle");
  }

  bool InputSubRip::preRun(){
    std::string inputPath = config->getString("input");
    if (isPiped) {
      source = &std::cin;
      return true;
    }
    source = &fileSource;
    fileSource.close();
    fileSource.open(inputPath.c_str());
    if (!fileSource.is_open()){
      Util::logExitReason(ER_READ_START_FAILURE, "Could not open file %s: %s", inputPath.c_str(), strerror(errno));
      return false;
    }
    return true;
  }

  bool InputSubRip::checkArguments(){
    isPiped = config->getString("input") == "-";
    if (config->getString("streamname").size()) {
      if (config->getString("output") != "-"){
        Util::logExitReason(ER_FORMAT_SPECIFIC, "File output in player mode not supported");
        return false;
      }
    }
    return true;
  }

  bool InputSubRip::readHeader(){
    if (!source->good()) {
      Util::logExitReason(ER_READ_START_FAILURE, "Reading header for '%s' failed: Could not open input stream", config->getString("input").c_str());
      return false;
    }
    meta.reInit(isSingular() ? streamName : "");
    parseStreamHeader();

    getNext();
    while (thisPacket){
      meta.update(thisPacket);
      getNext();
    }
    return true;
  }

  void InputSubRip::parseStreamHeader() {
    size_t idx = meta.addTrack();
    meta.setID(idx, 0);
    meta.setType(idx, "meta");
    meta.setCodec(idx, "subtitle");
  }

  void InputSubRip::getNext(size_t idx){
    size_t beforePos = isPiped ? 0 : (size_t)fileSource.tellg();
    thisPacket.null();
    std::string line;

    uint32_t index;
    uint32_t timestamp;
    uint32_t duration;
    int lineNr = 0;
    std::string data;

    while (std::getline(*source, line)) { // && !line.empty()){
      if (line.size() >= 7 && line.substr(0, 7) == "WEBVTT"){
        vtt = true;
        std::getline(*source, line);
        lineNr++;
      }
      lineNr++;

      if (line.empty() || (line.size() == 1 && line.at(0) == '\r')){
        static JSON::Value thisPack;
        thisPack.null();
        thisPack["trackid"] = 0;
        thisPack["bpos"] = beforePos;
        thisPack["data"] = data;
        thisPack["index"] = index;
        thisPack["time"] = timestamp;
        thisPack["duration"] = duration;

        // Write the json value to lastpack
        std::string tmpStr = thisPack.toNetPacked();
        thisPacket.reInit(tmpStr.data(), tmpStr.size());
        thisIdx = 0;
        thisTime = thisPacket.getTime();
        lineNr = 0;
        if (vtt){lineNr++;}
        return;
      }else{
        if (lineNr == 1){
          index = atoi(line.c_str());
        }else if (lineNr == 2){
          // timestamp
          int from_hour = 0;
          int from_min = 0;
          int from_sec = 0;
          int from_ms = 0;

          int to_hour = 0;
          int to_min = 0;
          int to_sec = 0;
          int to_ms = 0;
          // SubRip uses a comma before the milliseconds, WebVTT a period: accept both
          sscanf(line.c_str(), "%d:%d:%d%*[.,]%d --> %d:%d:%d%*[.,]%d", &from_hour, &from_min, &from_sec, &from_ms,
                 &to_hour, &to_min, &to_sec, &to_ms);
          timestamp = (from_hour * 60 * 60 * 1000) + (from_min * 60 * 1000) + (from_sec * 1000) + from_ms;
          duration = ((to_hour * 60 * 60 * 1000) + (to_min * 60 * 1000) + (to_sec * 1000) + to_ms) - timestamp;
        }else{
          // subtitle
          if (data.size() > 1){data.append("\n");}
          data.append(line);
        }
      }
    }
    // Reached EOF without a trailing blank line, emit final subtitle that is pending in data
    if (data.size() && lineNr > 2) {
      static JSON::Value thisPack;
      thisPack.null();
      thisPack["trackid"] = 0;
      thisPack["bpos"] = beforePos;
      thisPack["data"] = data;
      thisPack["index"] = index;
      thisPack["time"] = timestamp;
      thisPack["duration"] = duration;
      std::string tmpStr = thisPack.toNetPacked();
      thisPacket.reInit(tmpStr.data(), tmpStr.size());
      thisIdx = 0;
      thisTime = thisPacket.getTime();
      return;
    }
    thisPacket.null();
  }

  void InputSubRip::seek(uint64_t seekTime, size_t idx) {
    fileSource.clear();
    fileSource.seekg(0, fileSource.beg);
  }
}// namespace Mist
