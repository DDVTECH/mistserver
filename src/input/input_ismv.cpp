#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mist/defines.h>
#include <mist/stream.h>
#include <string>

#include "input_ismv.h"

namespace Mist{
  InputISMV::InputISMV(Util::Config *cfg) : Input(cfg){
    capa["name"] = "ISMV";
    capa["desc"] = "This input allows you to stream ISMV Video on Demand files.";
    capa["source_match"] = "/*.ismv";
    capa["source_prefill"] = "/";
#if defined(__CYGWIN__)
    capa["source_syntax"] = "/cygdrive/[DRIVE/path/to/][file_name]";
#else
    capa["source_syntax"] = "/[path/to/][file_name]";
#endif
    capa["source_help"] = "Location where MistServer can find the input file.";
    capa["priority"] = 9;
    capa["codecs"]["video"].append("H264");
    capa["codecs"]["audio"].append("AAC");

    inFile = 0;
  }

  bool InputISMV::checkArguments(){
    if (config->getString("input") == "-") {
      Util::logExitReason(ER_FORMAT_SPECIFIC, "Input from stdin not yet supported");
      return false;
    }
    if (config->getString("streamname").size()) {
      if (config->getString("output") != "-"){
        Util::logExitReason(ER_FORMAT_SPECIFIC, "File output in player mode not supported");
        return false;
      }
    }
    return true;
  }

  bool InputISMV::preRun(){
    std::string inputPath = config->getString("input");
    inFile = fopen(inputPath.c_str(), "r");
    if (!inFile){
      Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed", inputPath.c_str());
      return false;
    }
    return true;
  }

  bool InputISMV::readHeader(){
    if (!inFile){
      Util::logExitReason(ER_READ_START_FAILURE, "Reading header for '%s' failed: Could not open input stream", config->getString("input").c_str());
      return false;
    }
    meta.reInit(streamName);
    // parse ismv header
    fseek(inFile, 0, SEEK_SET);
    // Moov box comes before all fragments
    while (MP4::readBoxType(inFile) != "moov") {
      if (!MP4::skipBox(inFile)) {
        Util::logExitReason(ER_FORMAT_SPECIFIC, "Header read for '%s' failed: no moov", config->getString("input").c_str());
        return false;
      }
    }
    MP4::MOOV moovBox;
    moovBox.read(inFile);
    parseMoov(moovBox);

    // Keys point at the moof holding their first sample; times are in ms, from each track's timescale
    std::map<size_t, uint64_t> duration;
    std::deque<fragSample> samples;
    uint64_t moofPos;
    while (readFragment(samples, moofPos)) {
      for (const fragSample & s : samples) {
        if (s.trackIdx == INVALID_TRACK_ID) { continue; }
        uint64_t scale = timeScale[s.trackIdx];
        // The decode time in tfdt is exact, where summed (rounded) sample durations may drift
        if (s.hasDecodeTime) { duration[s.trackIdx] = s.decodeTime; }
        bool key = M.getType(s.trackIdx) != "video" || s.flaggedKey;
        meta.update(duration[s.trackIdx] * 1000 / scale, s.offset * 1000 / (int64_t)scale, s.trackIdx, s.size, moofPos, key);
        duration[s.trackIdx] += s.duration;
      }
    }
    return true;
  }

  void InputISMV::getNext(size_t idx){
    thisPacket.null();

    if (!buffered.size()){return;}

    seekPos thisPos = *buffered.begin();
    buffered.erase(buffered.begin());

    fseek(inFile, thisPos.position, SEEK_SET);
    dataPointer.allocate(thisPos.size);
    fread(dataPointer, thisPos.size, 1, inFile);

    thisPacket.genericFill(thisPos.time, thisPos.offset, M.getID(thisPos.trackId), dataPointer, thisPos.size, 0, thisPos.isKeyFrame);
    thisTime = thisPos.time;
    thisIdx = thisPos.trackId;

    if (buffered.size() < 2 * (idx == INVALID_TRACK_ID ? M.getValidTracks().size() : 1)){
      std::set<size_t> validTracks = M.getValidTracks();
      if (idx != INVALID_TRACK_ID){
        validTracks.clear();
        validTracks.insert(idx);
      }

      for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); it++){
        bufferFragmentData(*it, ++lastKeyNum[*it]);
      }
    }
    if (idx != INVALID_TRACK_ID && thisPacket.getTrackId() != M.getID(idx)){getNext(idx);}
  }

  void InputISMV::seek(uint64_t seekTime, size_t idx){
    buffered.clear();
    lastKeyNum.clear();

    // Select tracks
    std::set<size_t> validTracks = M.getValidTracks();
    if (idx != INVALID_TRACK_ID){
      validTracks.clear();
      validTracks.insert(idx);
    }

    // For each selected track
    for (std::set<size_t>::iterator it = validTracks.begin(); it != validTracks.end(); ++it){
      DTSC::Keys keys(M.keys(*it));
      uint32_t i;
      for (i = keys.getFirstValid(); i < keys.getEndValid(); i++){
        if (keys.getTime(i) >= seekTime){break;}
      }
      INFO_MSG("ISMV seek frag %zu:%" PRIu32, *it, i);
      bufferFragmentData(*it, i);
      lastKeyNum[*it] = i;
    }
  }

  void InputISMV::parseMoov(MP4::MOOV &moovBox){
    std::deque<MP4::TRAK> trak = moovBox.getChildren<MP4::TRAK>();
    for (std::deque<MP4::TRAK>::iterator it = trak.begin(); it != trak.end(); it++){
      size_t tNumber = meta.addTrack();

      meta.setID(tNumber, it->getChild<MP4::TKHD>().getTrackID());

      MP4::MDIA mdia = it->getChild<MP4::MDIA>();
      // Smooth Streaming uses 10MHz, but any timescale is allowed
      timeScale[tNumber] = mdia.getChild<MP4::MDHD>().getTimeScale();
      if (!timeScale[tNumber]) { timeScale[tNumber] = 10000000; }

      MP4::HDLR hdlr = mdia.getChild<MP4::HDLR>();
      if (hdlr.getHandlerType() == "soun"){meta.setType(tNumber, "audio");}
      if (hdlr.getHandlerType() == "vide"){meta.setType(tNumber, "video");}

      MP4::STSD stsd = mdia.getChild<MP4::MINF>().getChild<MP4::STBL>().getChild<MP4::STSD>();
      for (size_t i = 0; i < stsd.getEntryCount(); ++i){
        if (stsd.getEntry(i).isType("mp4a") || stsd.getEntry(i).isType("enca")){
          MP4::MP4A mp4aBox = (MP4::MP4A &)stsd.getEntry(i);
          meta.setCodec(tNumber, "AAC");
          meta.setInit(tNumber, mp4aBox.toAACInit());
          meta.setChannels(tNumber, mp4aBox.getChannelCount());
          meta.setSize(tNumber, mp4aBox.getSampleSize());
          meta.setRate(tNumber, mp4aBox.getSampleRate());
        }
        if (stsd.getEntry(i).isType("avc1") || stsd.getEntry(i).isType("encv")){
          MP4::AVC1 avc1Box = (MP4::AVC1 &)stsd.getEntry(i);
          meta.setCodec(tNumber, "H264");
          meta.setInit(tNumber, avc1Box.getCLAP().payload(), avc1Box.getCLAP().payloadSize());
          meta.setHeight(tNumber, avc1Box.getHeight());
          meta.setWidth(tNumber, avc1Box.getWidth());
        }
      }
    }
  }

  /// Reads the next moof box from the current file position, skipping any other boxes (such as
  /// the mdat of the previous fragment), and lists its samples with their absolute file positions.
  bool InputISMV::readFragment(std::deque<fragSample> & samples, uint64_t & moofPos) {
    samples.clear();
    while (MP4::readBoxType(inFile) != "moof") {
      if (!MP4::skipBox(inFile)) { return false; }
    }
    moofPos = ftell(inFile);
    MP4::MOOF moof;
    if (!moof.read(inFile)) { return false; }

    // Without data offsets, sample data follows in the mdat right after the moof
    uint64_t dataPos = ftell(inFile) + 8;
    bool firstTraf = true;
    bool noDur = false, noSize = false;
    std::deque<MP4::TRAF> trafs = moof.getChildren<MP4::TRAF>();
    for (MP4::TRAF & traf : trafs) {
      MP4::TFHD tfhd = traf.getChild<MP4::TFHD>();
      uint32_t tfhdFlags = tfhd.getFlags();
      size_t idx = M.trackIDToIndex(tfhd.getTrackID(), getpid());
      // Data offsets are relative to the moof, unless given explicitly or continuing after the previous track fragment
      uint64_t base = dataPos;
      if (tfhdFlags & MP4::tfhdBaseOffset) {
        base = tfhd.getBaseDataOffset();
      } else if ((tfhdFlags & MP4::tfhdBaseIsMoof) || firstTraf) {
        base = moofPos;
      }
      firstTraf = false;
      MP4::TFDT tfdt = traf.getChild<MP4::TFDT>();
      bool hasTfdt = tfdt.isType("tfdt");
      bool firstRun = true;
      bool firstSample = true;
      for (size_t j = 0; j < traf.getContentCount(); j++) {
        if (!traf.getContent(j).isType("trun")) { continue; }
        MP4::TRUN trun = (MP4::TRUN &)traf.getContent(j);
        uint32_t trunFlags = trun.getFlags();
        if (!(trunFlags & MP4::trunsampleDuration) && !(tfhdFlags & MP4::tfhdSampleDura)) { noDur = true; }
        if (!(trunFlags & MP4::trunsampleSize) && !(tfhdFlags & MP4::tfhdSampleSize)) { noSize = true; }
        if (trunFlags & MP4::trundataOffset) {
          dataPos = base + (int32_t)trun.getDataOffset();
        } else if (firstRun && (tfhdFlags & MP4::tfhdBaseOffset)) {
          dataPos = base;
        }
        firstRun = false;
        for (size_t i = 0; i < trun.getSampleInformationCount(); i++) {
          MP4::trunSampleInformation info = trun.getSampleInformation(i, &tfhd);
          fragSample s;
          s.trackIdx = idx;
          s.position = dataPos;
          s.size = info.sampleSize;
          s.duration = info.sampleDuration;
          s.offset = (trunFlags & MP4::trunsampleOffsets) ? (int32_t)info.sampleOffset : 0;
          // Without sample flags, each track fragment is assumed to start with a sync sample
          bool hasFlags = (trunFlags & MP4::trunsampleFlags) || (!i && (trunFlags & MP4::trunfirstSampleFlags)) ||
            (tfhdFlags & MP4::tfhdSampleFlag);
          s.flaggedKey = hasFlags ? !(info.sampleFlags & MP4::noKeySample) : firstSample;
          s.hasDecodeTime = firstSample && hasTfdt;
          s.decodeTime = s.hasDecodeTime ? tfdt.getBaseMediaDecodeTime() : 0;
          firstSample = false;
          samples.push_back(s);
          dataPos += info.sampleSize;
        }
      }
    }
    if (noDur) { WARN_MSG("Could not get sample duration from TRUN, TFHD or TREX box(es)!"); }
    if (noSize) { WARN_MSG("Could not get sample size from TRUN, TFHD or TREX box(es)!"); }
    return true;
  }

  /// Buffers the samples of a key: from its first sample in the moof at the key's position, until
  /// all of its parts are buffered, continuing into the next fragments if needed. Times and offsets
  /// come from the metadata, so they match the header exactly.
  void InputISMV::bufferFragmentData(size_t trackId, uint32_t keyNum){
    if (trackId == INVALID_TRACK_ID){return;}
    DTSC::Keys keys(M.keys(trackId));
    if (keyNum >= keys.getEndValid()){return;}
    DTSC::Parts parts(M.parts(trackId));
    uint64_t moofPos = keys.getBpos(keyNum);
    // Keys starting in the same fragment share its position: skip the ones before this key
    size_t skipKeys = 0;
    for (uint32_t k = keyNum; k > keys.getFirstValid() && keys.getBpos(k - 1) == moofPos; --k) { ++skipKeys; }
    // Find the key samples the same way readHeader() does: the first sample of a track always starts a key
    bool video = M.getType(trackId) == "video";
    bool firstOfTrack = moofPos == keys.getBpos(keys.getFirstValid());
    size_t part = keys.getFirstPart(keyNum);
    size_t partsLeft = keys.getParts(keyNum);
    uint64_t time = keys.getTime(keyNum);
    bool started = false;

    fseek(inFile, moofPos, SEEK_SET);
    std::deque<fragSample> samples;
    uint64_t fragPos;
    while (partsLeft && readFragment(samples, fragPos)) {
      for (const fragSample & s : samples) {
        if (s.trackIdx != trackId) { continue; }
        if (!started) {
          bool isKey = firstOfTrack || !video || s.flaggedKey;
          firstOfTrack = false;
          if (!isKey) { continue; }
          if (skipKeys) {
            --skipKeys;
            continue;
          }
          started = true;
        }
        seekPos myPos;
        myPos.position = s.position;
        myPos.trackId = trackId;
        myPos.time = time;
        myPos.duration = parts.getDuration(part);
        myPos.size = s.size;
        myPos.offset = parts.getOffset(part);
        myPos.isKeyFrame = (partsLeft == keys.getParts(keyNum));
        buffered.insert(myPos);
        time += parts.getDuration(part);
        ++part;
        if (!--partsLeft) { break; }
      }
    }
  }
}// namespace Mist
