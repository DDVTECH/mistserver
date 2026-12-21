#include "input_ogg.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mist/bitstream.h>
#include <mist/defines.h>
#include <mist/ogg.h>
#include <mist/opus.h>
#include <mist/stream.h>
#include <string>

namespace Mist{

  JSON::Value segment::toJSON(OGG::oggCodec myCodec){
    JSON::Value retval;
    retval["time"] = time;
    retval["trackid"] = tid;
    std::string tmpString = "";
    for (size_t i = 0; i < parts.size(); i++){tmpString += parts[i];}
    retval["data"] = tmpString;
    retval["bpos"] = bytepos;
    if (myCodec == OGG::THEORA){
      if (!theora::isHeader(tmpString.data(), tmpString.size())){
        theora::header tmpHeader((char *)tmpString.data(), tmpString.size());
        if (tmpHeader.getFTYPE() == 0){retval["keyframe"] = 1;}
      }
    }
    return retval;
  }

  InputOGG::InputOGG(Util::Config *cfg) : Input(cfg){
    capa["name"] = "OGG";
    capa["desc"] = "This input allows streaming of OGG files as Video on Demand.";
    capa["source_match"] = "/*.ogg";
    capa["source_prefill"] = "/";
#if defined(__CYGWIN__)
    capa["source_syntax"] = "/cygdrive/[DRIVE/path/to/][file_name]";
#else
    capa["source_syntax"] = "/[path/to/][file_name]";
#endif
    capa["source_help"] = "Location where MistServer can find the input file.";
    capa["source_file"] = "$source";
    capa["codecs"]["video"].append("theora");
    capa["codecs"]["audio"].append("vorbis");
    capa["codecs"]["audio"].append("opus");
  }

  bool InputOGG::checkArguments(){
    return true;
  }

  bool InputOGG::preRun(){
    std::string inputPath = config->getString("input");
    if (inputPath == "-") {
      inFile = stdin;
      // Regular files redirected to stdin can seek; pipes cannot
      if (fseek(inFile, 0, SEEK_CUR)) {
        Util::logExitReason(ER_FORMAT_SPECIFIC, "OGG input requires a seekable source, and stdin is not seekable");
        return false;
      }
      return true;
    }
    // open File
    inFile = fopen(inputPath.c_str(), "r");
    if (!inFile){
      Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed", inputPath.c_str());
      return false;
    }
    return true;
  }

  /// Sets up the codec-specific parsing state in oggTracks for the given track index
  void InputOGG::parseCodecState(size_t idx, OGG::Page & bosPage) {
    if (memcmp(bosPage.getSegment(0) + 1, "theora", 6) == 0) {
      theora::header tmpHead((char *)bosPage.getSegment(0), bosPage.getSegmentLen(0));
      oggTracks[idx].codec = OGG::THEORA;
      oggTracks[idx].msPerFrame = (double)(tmpHead.getFRD() * 1000) / (double)tmpHead.getFRN();
      oggTracks[idx].KFGShift = tmpHead.getKFGShift(); // store KFGShift for granule calculations
      return;
    }
    if (memcmp(bosPage.getSegment(0) + 1, "vorbis", 6) == 0) {
      vorbis::header tmpHead((char *)bosPage.getSegment(0), bosPage.getSegmentLen(0));
      oggTracks[idx].codec = OGG::VORBIS;
      oggTracks[idx].msPerFrame = (double)1000.0f / tmpHead.getAudioSampleRate();
      oggTracks[idx].channels = tmpHead.getAudioChannels();
      oggTracks[idx].blockSize[0] = 1 << tmpHead.getBlockSize0();
      oggTracks[idx].blockSize[1] = 1 << tmpHead.getBlockSize1();
      return;
    }
    if (memcmp(bosPage.getSegment(0), "OpusHead", 8) == 0) {
      oggTracks[idx].codec = OGG::OPUS;
      return;
    }
  }

  /// When the header was loaded from a cached DTSH file, readHeader() is skipped and
  /// the codec-specific parsing state is never set up. So, let's reconstruct it here.
  void InputOGG::postHeader() {
    if (oggTracks.size() || !inFile) return;
    fseek(inFile, 0, SEEK_SET);
    OGG::Page myPage;
    while (myPage.read(inFile)) {
      size_t idx = M.trackIDToIndex(myPage.getBitstreamSerialNumber());
      if (idx == INVALID_TRACK_ID) continue;
      if (myPage.getHeaderType() & OGG::BeginOfStream) {
        parseCodecState(idx, myPage);
        continue;
      }
      bool readAllHeaders = true;
      for (auto it : oggTracks) {
        if (it.second.parsedHeaders) continue;
        readAllHeaders = false;
        break;
      }
      if (readAllHeaders) break;
      if (!oggTracks.count(idx)) continue;
      if (oggTracks[idx].codec != OGG::VORBIS) {
        oggTracks[idx].parsedHeaders = true;
        continue;
      }
      for (size_t i = 0; i < myPage.getAllSegments().size(); i++) {
        vorbis::header tmpHead((char *)myPage.getSegment(i), myPage.getSegmentLen(i));
        if (tmpHead.isHeader() && tmpHead.getHeaderType() == 5) {
          oggTracks[idx].vModes = tmpHead.readModeDeque(oggTracks[idx].channels);
          oggTracks[idx].parsedHeaders = true;
        }
      }
    }
    clearerr(inFile);
    fseek(inFile, 0, SEEK_SET);
  }

  void InputOGG::parseBeginOfStream(OGG::Page &bosPage){
    // Track IDs are the bitstream serial numbers
    size_t tid = bosPage.getBitstreamSerialNumber();
    size_t idx = M.trackIDToIndex(tid, getpid());
    if (idx == INVALID_TRACK_ID){idx = meta.addTrack();}
    parseCodecState(idx, bosPage);
    if (memcmp(bosPage.getSegment(0) + 1, "theora", 6) == 0){
      theora::header tmpHead((char *)bosPage.getSegment(0), bosPage.getSegmentLen(0));
      meta.setType(idx, "video");
      meta.setCodec(idx, "theora");
      meta.setID(idx, tid);
      meta.setFpks(idx, (double)(tmpHead.getFRN() * 1000) / tmpHead.getFRD());
      meta.setHeight(idx, tmpHead.getPICH());
      meta.setWidth(idx, tmpHead.getPICW());
      if (!M.getInit(idx).size()){
        std::string init = "  ";
        Bit::htobs((char *)init.data(), bosPage.getPayloadSize());
        init.append(bosPage.getSegment(0), bosPage.getSegmentLen(0));
        meta.setInit(idx, init);
      }
      INFO_MSG("Track with Ogg serial number %zu is %s", tid, M.getCodec(idx).c_str());
    }
    if (memcmp(bosPage.getSegment(0) + 1, "vorbis", 6) == 0){
      vorbis::header tmpHead((char *)bosPage.getSegment(0), bosPage.getSegmentLen(0));

      MEDIUM_MSG("vorbis trackID: %zu msperFrame %f ", tid, oggTracks[idx].msPerFrame);
      // Abusing .contBuffer for temporarily storing the idHeader
      bosPage.getSegment(0, oggTracks[idx].contBuffer);

      meta.setType(idx, "audio");
      meta.setCodec(idx, "vorbis");
      meta.setRate(idx, tmpHead.getAudioSampleRate());
      meta.setID(idx, tid);
      meta.setChannels(idx, tmpHead.getAudioChannels());
      INFO_MSG("Track with Ogg serial number %zu is %s", tid, M.getCodec(idx).c_str());
    }
    if (memcmp(bosPage.getSegment(0), "OpusHead", 8) == 0){
      meta.setType(idx, "audio");
      meta.setCodec(idx, "opus");
      meta.setRate(idx, 48000);
      meta.setID(idx, tid);
      meta.setInit(idx, bosPage.getSegment(0), bosPage.getSegmentLen(0));
      meta.setChannels(idx, M.getInit(idx)[9]);
      INFO_MSG("Track with Ogg serial number %zu is %s", tid, M.getCodec(idx).c_str());
    }
  }

  bool InputOGG::readHeader(){
    meta.reInit(config->getString("streamname"), true);
    OGG::Page myPage;
    fseek(inFile, 0, SEEK_SET);
    while (myPage.read(inFile)){// assumes all headers are sent before any data
      size_t tid = myPage.getBitstreamSerialNumber();
      size_t idx = M.trackIDToIndex(tid, getpid());
      if (myPage.getHeaderType() & OGG::BeginOfStream){
        parseBeginOfStream(myPage);
        MEDIUM_MSG("Read BeginOfStream for track %zu", tid);
        continue; // Continue reading next pages
      }

      bool readAllHeaders = true;
      for (std::map<size_t, OGG::oggTrack>::iterator it = oggTracks.begin(); it != oggTracks.end(); it++){
        if (!it->second.parsedHeaders){
          readAllHeaders = false;
          break;
        }
      }
      if (readAllHeaders){break;}
      // Skip pages of unknown tracks, and of tracks whose headers have all been read already
      if (idx == INVALID_TRACK_ID || (oggTracks.count(idx) && oggTracks[idx].parsedHeaders)) { continue; }

      // Parsing headers
      if (M.getCodec(idx) == "theora"){
        for (size_t i = 0; i < myPage.getAllSegments().size(); i++){
          size_t len = myPage.getSegmentLen(i);
          theora::header tmpHead((char *)myPage.getSegment(i), len);
          // Theora header packets end their page, so header pages only contain header packets
          if (!tmpHead.isHeader()) {
            Util::logExitReason(ER_FORMAT_SPECIFIC, "Reading header for '%s' failed: Theora header read failed", config->getString("input").c_str());
            return false;
          }
          switch (tmpHead.getHeaderType()){
          // Case 0 is being handled by parseBeginOfStream
          case 1:{
            std::string init = M.getInit(idx);
            init += (char)((len >> 8) & 0xFF);
            init += (char)(len & 0xFF);
            init.append(myPage.getSegment(i), len);
            meta.setInit(idx, init);
            break;
          }
          case 2:{
            std::string init = M.getInit(idx);
            init += (char)((len >> 8) & 0xFF);
            init += (char)(len & 0xFF);
            init.append(myPage.getSegment(i), len);
            meta.setInit(idx, init);
            oggTracks[idx].lastGran = 0;
            oggTracks[idx].parsedHeaders = true;
            break;
          }
          }
        }
      }

      if (M.getCodec(idx) == "vorbis"){
        for (size_t i = 0; i < myPage.getAllSegments().size(); i++){
          size_t len = myPage.getSegmentLen(i);
          vorbis::header tmpHead((char *)myPage.getSegment(i), len);
          if (!tmpHead.isHeader()){
            Util::logExitReason(ER_FORMAT_SPECIFIC, "Reading header for '%s' failed: Header read failed", config->getString("input").c_str());
            return false;
          }
          switch (tmpHead.getHeaderType()){
          // Case 1 is being handled by parseBeginOfStream
          case 3:{
            // we have the first header stored in contBuffer
            std::string init = M.getInit(idx);
            init += (char)0x02;
            // ID header size
            for (size_t j = 0; j < (oggTracks[idx].contBuffer.size() / 255); j++){
              init += (char)0xFF;
            }
            init += (char)(oggTracks[idx].contBuffer.size() % 255);
            // Comment header size
            for (size_t j = 0; j < (len / 255); j++){init += (char)0xFF;}
            init += (char)(len % 255);
            init += oggTracks[idx].contBuffer;
            oggTracks[idx].contBuffer.clear();
            init.append(myPage.getSegment(i), len);
            meta.setInit(idx, init);
            break;
          }
          case 5:{
            std::string init = M.getInit(idx);
            init.append(myPage.getSegment(i), len);
            meta.setInit(idx, init);
            oggTracks[idx].vModes = tmpHead.readModeDeque(oggTracks[idx].channels);
            oggTracks[idx].parsedHeaders = true;
            break;
          }
          }
        }
      }
      if (M.getCodec(idx) == "opus"){oggTracks[idx].parsedHeaders = true;}
    }

    for (std::map<size_t, OGG::oggTrack>::iterator it = oggTracks.begin(); it != oggTracks.end(); it++){
      fseek(inFile, 0, SEEK_SET);
      MEDIUM_MSG("Finding first data for track %zu", it->first);
      position tmp = seekFirstData(it->first);
      if (tmp.trackIdx != INVALID_TRACK_ID) { currentPositions.insert(tmp); }
    }
    getNext();
    while (thisPacket){
      char *data;
      size_t dataLen;
      thisPacket.getString("data", data, dataLen);
      meta.update(thisTime, thisPacket.getInt("offset"), thisIdx, dataLen, thisPacket.getInt("bpos"),
                  thisPacket.getFlag("keyframe"), thisPacket.getData().size());
      getNext();
    }
    return true;
  }

  position InputOGG::seekFirstData(size_t idx){
    fseek(inFile, 0, SEEK_SET);
    position res;
    res.time = 0;
    res.trackIdx = idx;
    res.segmentNo = 0;
    res.samples = 0;
    res.prevBlock = 0;
    bool readSuccesfull = true;
    bool quitloop = false;
    while (!quitloop){
      quitloop = true;
      res.bytepos = ftell(inFile);
      readSuccesfull = oggTracks[idx].myPage.read(inFile);
      if (!readSuccesfull){
        quitloop = true; // break :(
        break;
      }
      if (oggTracks[idx].myPage.getBitstreamSerialNumber() != M.getID(idx)){
        quitloop = false;
        continue;
      }
      // Data may start on the end-of-stream page, when a stream fits in a single page
      if (oggTracks[idx].myPage.getHeaderType() & (OGG::BeginOfStream | OGG::Continued)) {
        quitloop = false;
        continue;
      }
      // Keep searching while the page still contains header packets
      switch (oggTracks[idx].codec) {
        case OGG::OPUS:
          if (std::string(oggTracks[idx].myPage.getSegment(0), 2) == "Op") { quitloop = false; }
          break;
        case OGG::VORBIS: {
          vorbis::header tmpHead((char *)oggTracks[idx].myPage.getSegment(0), oggTracks[idx].myPage.getSegmentLen(0));
          if (tmpHead.isHeader()) { quitloop = false; }
          break;
        }
        case OGG::THEORA: {
          theora::header tmpHead((char *)oggTracks[idx].myPage.getSegment(0), oggTracks[idx].myPage.getSegmentLen(0));
          if (tmpHead.isHeader()) { quitloop = false; }
          break;
        }
        default: break;
      }
    }
    MEDIUM_MSG("seek first bytepos: %" PRIu64 " tid: %zu oggTracks[idx].myPage.getHeaderType(): %d ", res.bytepos, idx,
               oggTracks[idx].myPage.getHeaderType());
    if (!readSuccesfull) { res.trackIdx = INVALID_TRACK_ID; }
    return res;
  }

  void InputOGG::getNext(size_t idx){
    if (!currentPositions.size()){
      thisPacket.null();
      return;
    }
    bool lastCompleteSegment = false;
    position curPos = *currentPositions.begin();
    currentPositions.erase(currentPositions.begin());
    thisIdx = curPos.trackIdx;
    segment thisSegment;
    thisSegment.tid = M.getID(curPos.trackIdx);
    thisSegment.time = curPos.time;
    thisSegment.bytepos = curPos.bytepos + curPos.segmentNo;
    size_t oldSegNo = curPos.segmentNo;
    fseek(inFile, curPos.bytepos, SEEK_SET);
    OGG::Page curPage;
    curPage.read(inFile);
    thisSegment.parts.push_back(
        std::string(curPage.getSegment(curPos.segmentNo), curPage.getSegmentLen(curPos.segmentNo)));
    bool readFullPacket = false;
    size_t trackSerial = M.getID(curPos.trackIdx);
    if (curPos.segmentNo == curPage.getAllSegments().size() - 1){
      OGG::Page tmpPage;
      uint64_t bPos;
      while (!readFullPacket){
        bPos = ftell(inFile); //<-- :(
        if (!tmpPage.read(inFile)){break;}
        if (tmpPage.getBitstreamSerialNumber() != trackSerial) { continue; }
        curPos.bytepos = bPos;
        curPos.segmentNo = 0;
        if (tmpPage.getHeaderType() == OGG::Continued){
          thisSegment.parts.push_back(std::string(tmpPage.getSegment(0), tmpPage.getSegmentLen(0)));
          curPos.segmentNo = 1;
          if (tmpPage.getAllSegments().size() == 1){continue;}
        }else{
          lastCompleteSegment = true; // if this segment ends on the page, use granule to sync video time
        }
        readFullPacket = true;
      }
    }else{
      curPos.segmentNo++;

      if ((oggTracks[curPos.trackIdx].codec == OGG::THEORA || oggTracks[curPos.trackIdx].codec == OGG::VORBIS) &&
          curPage.getGranulePosition() != (0xFFFFFFFFFFFFFFFFull) &&
          curPos.segmentNo == curPage.getAllSegments().size() - 1) { // if the next segment is the last one on the page, the (theora) granule
                                                                     // should be used to sync the time for the current segment
        OGG::Page tmpPage;
        while (tmpPage.read(inFile) && tmpPage.getBitstreamSerialNumber() != trackSerial) {}
        if ((tmpPage.getBitstreamSerialNumber() == trackSerial) && tmpPage.getHeaderType() == OGG::Continued) {
          lastCompleteSegment = true; // this segment should be used to sync time using granule
        }
      }
      readFullPacket = true;
    }
    std::string tmpStr = thisSegment.toJSON(oggTracks[curPos.trackIdx].codec).toNetPacked();
    thisPacket.reInit(tmpStr.data(), tmpStr.size());

    if (oggTracks[curPos.trackIdx].codec == OGG::VORBIS) {
      size_t blockSize = 0;
      Utils::bitstreamLSBF packet;
      packet.append((char *)curPage.getSegment(oldSegNo), curPage.getSegmentLen(oldSegNo));
      if (!packet.get(1)){
        // Read index first
        size_t vModeIndex = packet.get(vorbis::ilog(oggTracks[curPos.trackIdx].vModes.size() - 1));
        blockSize = oggTracks[curPos.trackIdx].blockSize[oggTracks[curPos.trackIdx].vModes[vModeIndex].blockFlag]; // almost
                                                                                                                   // readable.
      }else{
        WARN_MSG("Packet type != 0");
      }
      // Count decoded samples instead of adding a duration per packet: rounding each packet to
      // whole milliseconds drifts over time, and a vorbis packet's duration depends on the block
      // size of the previous packet as well
      if (blockSize) {
        if (curPos.prevBlock) { curPos.samples += curPos.prevBlock / 4 + blockSize / 4; }
        curPos.prevBlock = blockSize;
      }
      uint64_t rate = M.getRate(curPos.trackIdx);
      curPos.time = rate ? (curPos.samples * 1000 / rate) : (uint64_t)(curPos.samples * oggTracks[curPos.trackIdx].msPerFrame);
      // The priming packet yields no samples; start the next one at 1ms since outputs drop a second packet at time 0
      if (!curPos.time && curPos.prevBlock) { curPos.time = 1; }
    } else if (oggTracks[curPos.trackIdx].codec == OGG::THEORA) {
      if (lastCompleteSegment == true && curPage.getGranulePosition() != (0xFFFFFFFFFFFFFFFFull)){// this segment should be used to sync time using granule
        uint64_t parseGranuleUpper = curPage.getGranulePosition() >> oggTracks[curPos.trackIdx].KFGShift;
        uint64_t parseGranuleLower(curPage.getGranulePosition() & ((1 << oggTracks[curPos.trackIdx].KFGShift) - 1));
        thisSegment.time = oggTracks[curPos.trackIdx].msPerFrame * (parseGranuleUpper + parseGranuleLower - 1);
        curPos.time = thisSegment.time;
        std::string tmpStr = thisSegment.toJSON(oggTracks[curPos.trackIdx].codec).toNetPacked();
        thisPacket.reInit(tmpStr.data(), tmpStr.size());
      }
      curPos.time += oggTracks[curPos.trackIdx].msPerFrame;
    } else if (oggTracks[curPos.trackIdx].codec == OGG::OPUS) {
      if (thisSegment.parts.size()){
        curPos.time += Opus::Opus_getDuration(thisSegment.parts.front().data());
      }
    }
    thisTime = thisPacket.getTime();
    if (readFullPacket){currentPositions.insert(curPos);}
  }// getnext()

  uint64_t InputOGG::calcGranuleTime(size_t tid, uint64_t granule){
    size_t idx = M.trackIDToIndex(tid, getpid());
    switch (oggTracks[idx].codec){
    case OGG::VORBIS:
      return granule * oggTracks[idx].msPerFrame; //= samples * samples per second
      break;
    case OGG::OPUS:
      return granule / 48; // always 48kHz
      break;
    case OGG::THEORA:{
      uint64_t parseGranuleUpper = granule >> oggTracks[idx].KFGShift;
      uint64_t parseGranuleLower = (granule & ((1 << oggTracks[idx].KFGShift) - 1));
      return (parseGranuleUpper + parseGranuleLower) * oggTracks[idx].msPerFrame; //= frames * msPerFrame
      break;
    }
    default: WARN_MSG("Unknown codec, can not calculate time from granule"); break;
    }
    return 0;
  }

#ifndef _GNU_SOURCE
  void *memrchr(const void *s, int c, size_t n){
    const unsigned char *cp;
    if (n != 0){
      cp = (unsigned char *)s + n;
      do{
        if (*(--cp) == (unsigned char)c) return ((void *)cp);
      }while (--n != 0);
    }
    return ((void *)0);
  }
#endif

  void InputOGG::seek(uint64_t seekTime, size_t idx){
    currentPositions.clear();
    MEDIUM_MSG("Seeking to %" PRIu64 "ms", seekTime);

    // for every track
    std::set<size_t> seekTracks;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
      seekTracks.insert(it->first);
    }
    // In convert mode (and other modes without userSelect), fall back to all valid tracks
    if (!seekTracks.size()) { seekTracks = M.getValidTracks(); }
    for (auto it = seekTracks.begin(); it != seekTracks.end(); ++it) {
      // find first keyframe before keyframe with ms > seektime
      position tmpPos;
      tmpPos.trackIdx = *it;
      tmpPos.prevBlock = 0;
      DTSC::Keys keys(M.keys(*it));
      tmpPos.time = keys.getTime(keys.getFirstValid());
      tmpPos.bytepos = keys.getBpos(keys.getFirstValid());
      for (size_t i = keys.getFirstValid(); i < keys.getEndValid(); ++i){
        if (keys.getTime(i) > seekTime){
          break;
        }else{
          tmpPos.time = keys.getTime(i);
          tmpPos.bytepos = keys.getBpos(i);
        }
      }
      tmpPos.samples = M.getRate(*it) ? (tmpPos.time * M.getRate(*it) / 1000) : 0;
      MEDIUM_MSG("Found %" PRIu64 "ms for track %zu at %" PRIu64 " bytepos %" PRIu64, seekTime, *it, tmpPos.time, tmpPos.bytepos);
      int backChrs = std::min((uint64_t)280, tmpPos.bytepos - 1);
      fseek(inFile, tmpPos.bytepos - backChrs, SEEK_SET);
      char buffer[300];
      fread(buffer, 300, 1, inFile);
      char *loc = buffer + backChrs + 2; // start at tmpPos.bytepos+2
      while (loc && !(loc[0] == 'O' && loc[1] == 'g' && loc[2] == 'g' && loc[3] == 'S')){
        loc = (char *)memrchr(buffer, 'O', (loc - buffer) - 1); // seek reverse
      }
      if (!loc){
        INFO_MSG("Unable to find a page boundary starting @ %" PRIu64 ", track %zu", tmpPos.bytepos, *it);
        continue;
      }
      tmpPos.segmentNo = backChrs - (loc - buffer);
      tmpPos.bytepos -= tmpPos.segmentNo;
      MEDIUM_MSG("Track %zu, segment %" PRIu64 " found at bytepos %" PRIu64, *it, tmpPos.segmentNo, tmpPos.bytepos);

      currentPositions.insert(tmpPos);
    }
  }
}// namespace Mist
