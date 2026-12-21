#include "input_h264.h"

#include <mist/bitstream.h>
#include <mist/h264.h>
#include <mist/mp4_generic.h>

#include <string.h>

namespace Mist{
  InputH264::InputH264(Util::Config *cfg) : Input(cfg){
    capa["name"] = "H264";
    capa["desc"] = "This input allows you to take raw H264 Annex B data over a standard input "
                   "pipe, and turn it into a live stream.";
    capa["source_match"].append("h264-exec:*");
    capa["source_match"].append("/*.h264");
    capa["source_match"].append("/*.264");
    capa["source_prefill"].append("h264-exec:");
    capa["source_syntax"].append("h264-exec:[COMMAND]");
    capa["source_syntax"].append("h264:[COMMAND]");
#if defined(__CYGWIN__)
    capa["source_prefill"].append("/cygdrive/");
    capa["source_syntax"].append("/cygdrive/[DRIVE/path/to/][file_name]");
#else
    capa["source_prefill"].append("/");
    capa["source_syntax"].append("/[path/to/][file_name]");
#endif
    capa["source_help"] = "Run whatever command is given as if it's ran in the terminal, or read from a file. "
                          "MistServer will expect to receive raw H264 Annex B data from the command or file.";
    capa["always_match"].append("h264-exec:*");
    capa["priority"] = 0;
    capa["codecs"]["video"].append("H264");
    frameCount = 0;
    startTime = Util::bootMS();
  }

  bool InputH264::openStreamSource(){
    std::string inputStr = config->getString("input");

    if (inputStr.substr(0, 10) == "h264-exec:") {
      std::deque<std::string> args;
      Util::shellSplit(inputStr.substr(10), args);

      int fout = -1;
      inputProcess = Util::Procs::StartPiped(args, 0, &fout, 0);
      INFO_MSG("Reading from process %d: %s", inputProcess, inputStr.substr(10).c_str());
      myConn.open(-1, fout);
    } else if (inputStr == "-") {
      myConn.open(-1, STDIN_FILENO);
    } else {
      inFile = fopen(inputStr.c_str(), "r");
      if (!inFile) {
        Util::logExitReason(ER_READ_START_FAILURE, "Opening input '%s' failed", inputStr.c_str());
        return false;
      }
      myConn.close();
    }
    myConn.Received().splitter.assign("\000\000\001", 3);
    return true;
  }

  void InputH264::closeStreamSource() {
    if (inFile) {
      fclose(inFile);
      inFile = NULL;
    }
    if (inputProcess) {
      Util::Procs::Stop(inputProcess);
      inputProcess = 0;
    }
    myConn.close();
  }

  void InputH264::parseStreamHeader(){
    tNumber = meta.addTrack();
    meta.setType(tNumber, "video");
    meta.setCodec(tNumber, "H264");
    meta.setID(tNumber, tNumber);
    waitsSinceData = 0;
    VERYHIGH_MSG("Waiting for init data...");

    do { getNext(); } while (!M.getInit(tNumber).size() && thisPacket && !sourceEOF && !config->is_active);
    if (!M.getInit(tNumber).size()) {
      WARN_MSG("No SPS/PPS init data received before end of input!");
      return;
    }
    VERYHIGH_MSG("Init data received!");
    framePending = thisPacket;
  }

  /// Emits the next H264 frame as thisPacket: SPS/PPS update the track init, other non-frame NALs
  /// are prepended to the following frame. Leaves thisPacket null once the input is exhausted.
  void InputH264::getNext(size_t idx){
    if (framePending) {
      framePending = false;
      return;
    }

    // Take the next Annex B NAL unit, reading more input until one is complete or the source ends
    while (config->is_active) {
      uint32_t bytesToRead = myConn.Received().bytesToSplit();
      while (!bytesToRead && !sourceEOF) {
        if (inFile) {
          char buffer[16384];
          size_t bytesRead = fread(buffer, 1, sizeof(buffer), inFile);
          if (bytesRead > 0) {
            myConn.Received().append(buffer, bytesRead);
          } else if (feof(inFile)) {
            fclose(inFile);
            inFile = NULL;
            continue;
          } else {
            FAIL_MSG("Error reading from H264 file");
            thisPacket.null();
            Util::logExitReason(ER_UNKNOWN, "Error reading from H264 file");
            return;
          }
        } else if (myConn.spool()) {
          waitsSinceData = 0;
        } else if (!myConn || (inputProcess && !Util::Procs::childRunning(inputProcess))) {
          if (myConn.Received().bytes(10 * 1024 * 1024)) {
            myConn.Received().remove(lastNAL, myConn.Received().bytes(10 * 1024 * 1024));
            uint32_t tSize = lastNAL.size();
            while (tSize && !lastNAL[tSize - 1]) { --tSize; }
            lastNAL.truncate(tSize);
            lastNAL.append("\000\000\001", 3);
          }
          sourceEOF = true;
          Util::logExitReason(ER_CLEAN_EOF, "reached end of input");
          break;
        } else {
          Util::sleep(25);
          ++waitsSinceData;
          if (waitsSinceData > 5000 / 25 && (waitsSinceData % 40) == 0) {
            WARN_MSG("No H264 data received for > %us, killing source process", waitsSinceData * 25);
            Util::Procs::Stop(inputProcess);
            myConn.close();
          }
          continue;
        }
        bytesToRead = myConn.Received().bytesToSplit();
      }

      Util::ResizeablePointer NAL;
      if (bytesToRead) {
        myConn.Received().remove(NAL, bytesToRead);
      } else if (lastNAL.size()) {
        NAL.swap(lastNAL);
      } else {
        myConn.close();
        thisPacket.null();
        thisIdx = INVALID_TRACK_ID;
        thisTime = 0;
        return;
      }

      // Drop trailing zeroes from NAL
      {
        uint32_t nalSize = NAL.size() - 3;
        while (nalSize && !NAL[nalSize - 1]) { --nalSize; }
        if (!nalSize) { continue; }
        NAL.truncate(nalSize);
      }

      uint8_t nalType = NAL[0] & 0x1F;
      INSANE_MSG("NAL unit, type %u, size %zu", nalType, NAL.size());
      if (nalType == 7 || nalType == 8){
        if (nalType == 7) {
          spsInfo = NAL;
          h264::sequenceParameterSet sps(spsInfo, spsInfo.size());
          if (sps) {
            spsMeta = sps.chars;
            uint64_t delay = 2;
            h264::spsUnit spsU(spsInfo, spsInfo.size());
            if (spsU.vuiParametersPresentFlag && spsU.vuiParams.bitstreamRestrictionFlag) {
              delay = spsU.vuiParams.numReorderFrames;
            } else if (spsMeta.profile == 66 || spsMeta.cnt_type == 2) {
              delay = 0;
            }
            if (!spsParsed || delay > reorderDelay) { reorderDelay = delay; }
            spsParsed = true;
          }
        }
        if (nalType == 8) { ppsInfo = NAL; }
        if (!meta.getInit(tNumber).size() && spsInfo.size() && ppsInfo.size()){
          h264::sequenceParameterSet sps(spsInfo, spsInfo.size());
          if (sps) {
            meta.setWidth(tNumber, sps.chars.width);
            meta.setHeight(tNumber, sps.chars.height);
            meta.setFpks(tNumber, sps.chars.fps * 1000);
            if (M.getFpks(tNumber) < 100 || M.getFpks(tNumber) > 1000000) { meta.setFpks(tNumber, 0); }
          }
          MP4::AVCC avccBox;
          avccBox.setVersion(1);
          avccBox.setProfile(spsInfo[1]);
          avccBox.setCompatibleProfiles(spsInfo[2]);
          avccBox.setLevel(spsInfo[3]);
          avccBox.setSPSCount(1);
          avccBox.setSPS(spsInfo, spsInfo.size());
          avccBox.setPPSCount(1);
          avccBox.setPPS(ppsInfo, ppsInfo.size());
          meta.setInit(tNumber, avccBox.payload(), avccBox.payloadSize());
        }
        continue;
      }
      if (M.getInit(tNumber).size()){
        if (!nalType || nalType > 5) {
          prefixKey |= h264::isKeyframe(NAL, NAL.size());
          prefixNALs.push_back({});
          prefixNALs.back().swap(NAL);
          continue;
        }
        uint64_t ts = Util::bootMS() - startTime;
        int64_t offset = 0;
        if (M.getFpks(tNumber)) {
          ts = frameCount * 1000000 / M.getFpks(tNumber);
          offset = frameOffset(NAL, NAL.size(), nalType == 5) * 1000000 / (int64_t)M.getFpks(tNumber);
        }
        thisPacket.genericFill(ts, offset, tNumber, 0, 0, 0, prefixKey || h264::isKeyframe(NAL, NAL.size()));
        for (const auto & N : prefixNALs) { thisPacket.appendNal(N, N.size()); }
        prefixNALs.clear();
        prefixKey = false;
        thisPacket.appendNal(NAL, NAL.size());
        thisTime = ts;
        thisIdx = tNumber;
        ++frameCount;
        return;
      }
    }
    thisPacket.null();
  }

  /// Returns the composition offset (in frames) of the frame starting with the given slice NAL,
  /// based on its picture order count. Must be called once per frame, in decode order.
  int64_t InputH264::frameOffset(const char *nal, size_t len, bool isIDR) {
    if (isIDR) {
      gopStartFrame = frameCount;
      prevPocMsb = 0;
      prevPocLsb = 0;
    }
    // Only POC type 0 can signal an order different from decode order in a simple way
    if (!spsParsed || spsMeta.cnt_type != 0) { return 0; }

    // Parse the slice header up to pic_order_cnt_lsb (skipping emulation prevention bytes)
    Utils::bitstream bs;
    for (size_t i = 1; i < len && i < 64; i++) {
      if (i + 2 < len && !memcmp(nal + i, "\000\000\003", 3)) {
        bs.append(nal + i, 2);
        i += 2;
      } else {
        bs.append(nal + i, 1);
      }
    }
    bs.getUExpGolomb(); // first_mb_in_slice
    bs.getUExpGolomb(); // slice_type
    bs.getUExpGolomb(); // pic_parameter_set_id
    if (spsMeta.sep_col_plane) { bs.skip(2); } // colour_plane_id
    bs.skip(spsMeta.log2_max_frame_num); // frame_num
    if (!spsMeta.mbs_only && bs.get(1)) { bs.skip(1); } // field_pic_flag, bottom_field_flag
    if (isIDR) { bs.getUExpGolomb(); } // idr_pic_id
    uint64_t pocLsb = bs.get(spsMeta.log2_max_order_cnt);

    // Picture order count with wraparound of the LSB part (ITU-T H.264 8.2.1.1)
    int64_t maxLsb = 1ll << spsMeta.log2_max_order_cnt;
    int64_t pocMsb = prevPocMsb;
    if (pocLsb < prevPocLsb && (int64_t)(prevPocLsb - pocLsb) >= maxLsb / 2) {
      pocMsb += maxLsb;
    } else if (pocLsb > prevPocLsb && (int64_t)(pocLsb - prevPocLsb) > maxLsb / 2) {
      pocMsb -= maxLsb;
    }
    prevPocMsb = pocMsb;
    prevPocLsb = pocLsb;
    int64_t poc = pocMsb + (int64_t)pocLsb;

    // Frames advance the POC by 2; presentation index = IDR decode index + POC / 2
    int64_t offset = (int64_t)gopStartFrame + poc / 2 + (int64_t)reorderDelay - (int64_t)frameCount;
    if (offset < 0) {

      // Presentation would come before decoding: the reorder delay is larger than assumed
      reorderDelay += -offset;
      if (!warnedReorder) {
        WARN_MSG("Raising H264 reorder delay to %" PRIu64 " frames; earlier timestamps may be slightly off", reorderDelay);
        warnedReorder = true;
      }
      offset = 0;
    }
    return offset;
  }
}// namespace Mist
