#include "output_hls.h"

#include <mist/cache.h>
#include <mist/langcodes.h>
#include <mist/stream.h>
#include <mist/triggers.h>
#include <mist/url.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace Mist{
  bool OutHLS::isReadyForPlay(){
    if (!isInitialized){return false;}
    meta.reloadReplacedPagesIfNeeded();
    if (!M.getValidTracks().size()){return false;}
    uint32_t mainTrack = M.mainTrack();
    if (mainTrack == INVALID_TRACK_ID){return false;}
    DTSC::Fragments fragments(M.fragments(mainTrack));
    return fragments.getValidCount() > 4;
  }

  ///\brief Builds an index file for HTTP Live streaming.
  ///\return The index file for HTTP Live Streaming.
  std::string OutHLS::liveIndex(){
    std::stringstream result;
    selectDefaultTracks();
    result << "#EXTM3U\r\n";
    size_t audioId = INVALID_TRACK_ID;
    size_t vidTracks = 0;
    bool hasSubs = false;
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it){
      if (audioId == INVALID_TRACK_ID && M.getType(it->first) == "audio"){audioId = it->first;}
      if (!hasSubs && M.getCodec(it->first) == "subtitle"){hasSubs = true;}
    }
    std::string tknStr;
    if (tkn.size() && Comms::tknMode & 0x04){tknStr = "?tkn=" + tkn;}
    if (targetParams.count("start")){
      if (tknStr.size()){ tknStr += "&"; }else{ tknStr = "?"; }
      tknStr += "start="+targetParams["start"];
    }
    if (targetParams.count("stop")){
      if (tknStr.size()){ tknStr += "&"; }else{ tknStr = "?"; }
      tknStr += "stop="+targetParams["stop"];
    }
    for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); ++it){
      if (M.getType(it->first) == "video"){
        ++vidTracks;
        int bWidth = M.getBps(it->first);
        if (bWidth < 5){bWidth = 5;}
        if (audioId != INVALID_TRACK_ID){bWidth += M.getBps(audioId);}
        result << "#EXT-X-STREAM-INF:PROGRAM-ID=1,BANDWIDTH=" << (bWidth * 8);
        result << ",RESOLUTION=" << M.getWidth(it->first) << "x" << M.getHeight(it->first);
        if (M.getFpks(it->first)){
          result << ",FRAME-RATE=" << (float)M.getFpks(it->first) / 1000;
        }
        if (hasSubs){result << ",SUBTITLES=\"sub1\"";}
        result << ",CODECS=\"";
        result << Util::codecString(M.getCodec(it->first), M.getInit(it->first));
        if (audioId != INVALID_TRACK_ID){
          result << "," << Util::codecString(M.getCodec(audioId), M.getInit(audioId));
        }
        result << "\"\r\n" << it->first;
        if (audioId != INVALID_TRACK_ID){result << "_" << audioId;}
        result << "/index.m3u8" << tknStr << "\r\n";
      }else if (M.getCodec(it->first) == "subtitle"){

        if (M.getLang(it->first).empty()){meta.setLang(it->first, "und");}

        result << "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"sub1\",LANGUAGE=\"" << M.getLang(it->first)
               << "\",NAME=\"" << Encodings::ISO639::decode(M.getLang(it->first))
               << "\",AUTOSELECT=NO,DEFAULT=NO,FORCED=NO,URI=\"" << it->first << "/index.m3u8" << tknStr << "\""
               << "\r\n";
      }
    }

    if (!vidTracks){
      if (audioId != INVALID_TRACK_ID){
        // Audio only playlist
        result << "#EXT-X-STREAM-INF:PROGRAM-ID=1,BANDWIDTH=" << (M.getBps(audioId) * 8);
        result << ",CODECS=\"" << Util::codecString(M.getCodec(audioId), M.getInit(audioId)) << "\"";
        result << "\r\n";
        result << audioId << "/index.m3u8" << tknStr << "\r\n";
      }else{
        // No compatible tracks at all
        return "";
      }
    }
    return result.str();
  }

  std::string OutHLS::liveIndex(size_t tid, const std::string &tknStr, const std::string &urlPrefix){
    //Timing track is current track, unless non-video, then time by video track
    size_t timingTid = tid;
    if (M.getType(timingTid) != "video"){timingTid = M.mainTrack();}
    if (timingTid == INVALID_TRACK_ID){timingTid = tid;}

    uint64_t systemBoot = 0;
    if (M.getLive()) {
      systemBoot = Util::getGlobalConfig("systemBoot").asInt();
      if (!systemBoot) { systemBoot = Util::unixMS() - Util::bootMS(); }
    }

    std::stringstream result;
    // parse single track
    uint32_t targetDuration = (M.biggestFragment(timingTid) / 1000) + 1;
    result << "#EXTM3U\r\n#EXT-X-VERSION:";

    result << (M.getEncryption(tid) == "" ? "3" : "5");

    result << "\r\n#EXT-X-TARGETDURATION:" << targetDuration << "\r\n";

    if (M.getEncryption(tid) != ""){
      result << "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"";
      result << "urlHere";
      result << "\",KEYFORMAT=\"com.apple.streamingkeydelivery" << std::endl;
    }

    std::deque<std::string> lines;
    std::deque<uint16_t> durations;
    uint32_t totalDuration = 0;
    DTSC::Keys keys(M.keys(timingTid));
    DTSC::Fragments fragments(M.fragments(timingTid));
    uint32_t firstFragment = fragments.getFirstValid();
    uint32_t endFragment = fragments.getEndValid();
    for (int i = firstFragment; i < endFragment; i++){
      uint64_t duration = fragments.getDuration(i);
      size_t keyNumber = fragments.getFirstKey(i);
      uint64_t startTime = keys.getTime(keyNumber);
      if (!duration){duration = M.getLastms(timingTid) - startTime;}
      if (startTime + duration < M.getFirstms(timingTid)){continue;}
      if (startTime >= M.getLastms(timingTid)){continue;}
      if (startTime + duration > M.getLastms(timingTid)){duration = M.getLastms(timingTid) - startTime;}
      double floatDur = (double)duration / 1000;
      char lineBuf[512];
      std::string dateTimeLine;
      if (M.getLive()) {
        uint64_t unixMs = M.packetTimeToUnixMs(startTime, systemBoot);
        if (unixMs) { dateTimeLine = "#EXT-X-PROGRAM-DATE-TIME:" + Util::getUTCStringMillis(unixMs) + "\r\n"; }
      }

      if (M.getCodec(tid) == "subtitle"){
        snprintf(lineBuf, sizeof(lineBuf), "%s#EXTINF:%f,\r\n../../../%s.webvtt?meta=%zu&from=%" PRIu64 "&to=%" PRIu64 "\r\n",
                 dateTimeLine.c_str(), (double)duration / 1000, streamName.c_str(), tid, startTime, startTime + duration);
      }else{
        snprintf(lineBuf, sizeof(lineBuf), "%s#EXTINF:%f,\r\n%s%" PRIu64 "_%" PRIu64 ".ts%s\r\n", dateTimeLine.c_str(),
                 floatDur, urlPrefix.c_str(), startTime, startTime + duration, tknStr.c_str());
      }
      totalDuration += duration;
      durations.push_back(duration);
      lines.push_back(lineBuf);
    }
    size_t skippedLines = 0;
    if (M.getLive() && lines.size() > 1){
      // only print the last segment when non-live
      lines.pop_back();
      totalDuration -= durations.back();
      durations.pop_back();
      // skip the first two segments when live, unless that brings us under 4 target durations
      while (durations.size() && (totalDuration - durations.front()) > (targetDuration * 4000) && skippedLines < 2){
        lines.pop_front();
        totalDuration -= durations.front();
        durations.pop_front();
        ++skippedLines;
      }
      /*LTS-START*/
      // remove lines to reduce size towards listlimit setting - but keep at least 4X target
      // duration available
      uint64_t listlimit = config->getInteger("listlimit");
      if (listlimit){
        while (lines.size() > listlimit && (totalDuration - durations.front()) > (targetDuration * 4000)){
          lines.pop_front();
          totalDuration -= durations.front();
          durations.pop_front();
          ++skippedLines;
        }
      }
      /*LTS-END*/
    }

    result << "#EXT-X-MEDIA-SEQUENCE:" << firstFragment + skippedLines << "\r\n";

    for (std::deque<std::string>::iterator it = lines.begin(); it != lines.end(); it++){
      result << *it;
    }
    if (!M.getLive() || !totalDuration){result << "#EXT-X-ENDLIST\r\n";}
    HIGH_MSG("Sending this index: %s", result.str().c_str());
    return result.str();
  }

  OutHLS::OutHLS(Socket::Connection & conn, Util::Config & _cfg, JSON::Value & _capa) : TSOutput(conn, _cfg, _capa) {
    uaDelay = 0;
    if (!targetParams.count("realtime")) { realTime = 0; }
    until = 0xFFFFFFFFFFFFFFFFull;
    useCache = !config->getBool("nocache");
    // If this connection is a socket and not already connected to stdio, connect it to stdio.
    if (myConn.getPureSocket() != -1 && myConn.getSocket() != STDIN_FILENO && myConn.getSocket() != STDOUT_FILENO){
      std::string host = getConnectedHost();
      dup2(myConn.getSocket(), STDIN_FILENO);
      dup2(myConn.getSocket(), STDOUT_FILENO);
      myConn.open(STDOUT_FILENO, STDIN_FILENO);
      myConn.setHost(host);
    }
  }

  void OutHLS::preHTTP() {
    if (H.method != "PUT" && H.method != "POST") {
      HTTPOutput::preHTTP();
      return;
    }

    if (checkStreamKey()) {
      if (!streamName.size()) {
        onFail("Stream key rejected for push");
        return;
      }
    } else {
      if (Triggers::shouldTrigger("PUSH_REWRITE")) {
        std::string payload = reqUrl + "\n" + getConnectedHost() + "\n" + streamName;
        std::string newStream = streamName;
        Triggers::doTrigger("PUSH_REWRITE", payload, "", false, newStream);
        if (!newStream.size()) {
          FAIL_MSG("Push from %s to URL %s rejected - PUSH_REWRITE trigger blanked the URL", getConnectedHost().c_str(),
                   reqUrl.c_str());
          onFail("Pushing not allowed");
        } else {
          streamName = newStream;
        }
      }

      if (!allowPush(H.GetVar("password"))) {
        onFail("Pushing not allowed");
        return;
      }
    }

    if (H.headerOnly) { bodyData.assign(H.BuildRequest()); }

    H.headerOnly = false;
  }

  OutHLS::~OutHLS(){}

  void OutHLS::init(Util::Config *cfg, JSON::Value & capa) {
    HTTPOutput::init(cfg, capa);
    capa["name"] = "HLS";
    capa["friendly"] = "Apple segmented over HTTP (HLS)";
    capa["desc"] =
        "Segmented streaming in Apple (TS-based) format over HTTP ( = HTTP Live Streaming)";
    capa["url_rel"] = "/hls/$/index.m3u8";
    capa["url_prefix"] = "/hls/$/";
    capa["codecs"][0u][0u].append("+HEVC");
    capa["codecs"][0u][1u].append("+H264");
    capa["codecs"][0u][2u].append("+MPEG2");
    capa["codecs"][0u][3u].append("+AAC");
    capa["codecs"][0u][4u].append("+MP3");
    capa["codecs"][0u][5u].append("+AC3");
    capa["codecs"][0u][6u].append("+MP2");
    capa["codecs"][0u][7u].append("+subtitle");
    { // playback method
      JSON::Value & M = capa["methods"].append();
      M["hrn"] = "HLS (TS)";
      M["handler"] = "http";
      M["type"] = "html5/application/vnd.apple.mpegurl";
      M["ttff"] = "segs";
      M["ttff_segs"] = 3;
      M["latency"] = "frag*1.5";
      M["bw"].fromString("[4, 184, 16, true]");
      M["control"] = 10;
      M["stability"] = 8;
      M["cpu_server"] = 2;
      M["permissibility"] = 10;
      M["abr"] = true;
    }
    // MP3 only works on Edge/Apple
    capa["exceptions"]["codec:MP3"].fromString(R"-([
      ["blacklist",["Mozilla/"]],
      ["whitelist",["iPad","iPhone","iPod","MacIntel","Edge"]]
    ])-");
    capa["exceptions"]["codec:HEVC"].fromString("[[\"blacklist\"]]");

    cfg->addOption("listlimit", R"-({
      "arg":"integer","default":0,
      "short":"y","long":"list-limit",
      "help":"Maximum number of segments in live playlists (0 = infinite)."
    })-");
    capa["optional"]["listlimit"]["name"] = "Live playlist limit";
    capa["optional"]["listlimit"]["help"] =
        "Maximum number of parts in live playlists. (0 = infinite)";
    capa["optional"]["listlimit"]["default"] = 0;
    capa["optional"]["listlimit"]["type"] = "uint";
    capa["optional"]["listlimit"]["option"] = "--list-limit";

    cfg->addOption("nocache", R"-({
      "short":"c","long":"nocache"
      "help":"Do not use cache.",
    })-");
    capa["optional"]["nocache"]["name"] = "Cache disabled";
    capa["optional"]["nocache"]["help"] = "Toggles the use of the cache";
    capa["optional"]["nocache"]["option"] = "--nocache";

    cfg->addOption("chunkpath", R"-({
      "arg":"string","default":"",
      "short":"e","long":"chunkpath",
      "help":"Alternate URL path to prepend to chunk paths, for serving through e.g. a CDN"
    })-");
    capa["optional"]["chunkpath"]["name"] = "Prepend path for chunks";
    capa["optional"]["chunkpath"]["help"] =
        "Chunks will be served from this path.";
    capa["optional"]["chunkpath"]["default"] = "";
    capa["optional"]["chunkpath"]["type"] = "str";
    capa["optional"]["chunkpath"]["option"] = "--chunkpath";
    capa["optional"]["chunkpath"]["short"] = "e";
    capa["optional"]["chunkpath"]["default"] = "";
  }

  void OutHLS::respondHTTP(const HTTP::Parser & req, bool headersOnly) {
    if (pushing) {
      if (rawIdx == INVALID_TRACK_ID) {
        DTSC::TrackMetadata trkDta;
        trkDta.type = "meta";
        trkDta.codec = "rawhls";
        rawIdx = meta.addOrResumeTrack(trkDta);
        meta.setID(rawIdx, 1);
        userSelect[rawIdx].reload(streamName, rawIdx, COMM_STATUS_ACTSOURCEDNT);
      }

      uint64_t packetTime = Util::bootMS();
      bufferLivePacket(packetTime, 0, rawIdx, bodyData, bodyData.size(), 0, true);

      bodyData.truncate(0);

      H.Clean();
      H.SetHeader("Content-Type", "text/xml");
      H.SetHeader("Server", APPIDENT);
      H.setCORSHeaders();

      H.SendResponse("204", "No content", myConn);
      responded = true;
      return;
    }

    HTTPOutput::respondHTTP(req, headersOnly);
    initialize();

    if (req.url == "/crossdomain.xml") {
      H.SetHeader("Content-Type", "text/xml");
      if (req.method == "OPTIONS") {
        H.StartResponse("204", "No content", req, myConn);
        responded = true;
        return;
      }
      H.SetBody(R"-(<?xml version="1.0"?>
      <!DOCTYPE cross-domain-policy SYSTEM "http://www.adobe.com/xml/dtds/cross-domain-policy.dtd">
      <cross-domain-policy>
        <allow-access-from domain="*" />
        <site-control permitted-cross-domain-policies="all"/>
      </cross-domain-policy>)-");
      H.StartResponse("200", "OK", req, myConn);
      if (headersOnly) {
        H.Chunkify(0, 0, myConn);
        responded = true;
        return;
      }
      responded = true;
      return;
    } // crossdomain.xml

    if (req.method == "OPTIONS") {
      bool isTS = (HTTP::URL(req.url).getExt().substr(0, 3) != "m3u");
      H.Clean();
      H.setCORSHeaders();
      if (isTS){
        H.SetHeader("Content-Type", "video/mp2t");
      }else{
        H.SetHeader("Content-Type", "application/vnd.apple.mpegurl");
      }
      if (isTS && !(!(Comms::tknMode & 0x04) || config->getOption("chunkpath"))){
        uint64_t dura = 120000;
        if (M && M.getValidTracks().size()){
          size_t mTrk = M.mainTrack();
          if (mTrk != INVALID_TRACK_ID){dura = M.getDuration(mTrk);}
        }
        H.SetHeader("Cache-Control",
                    "public, max-age=" +
                        JSON::Value(dura / 1000).asString() +
                        ", immutable");
        H.SetHeader("Pragma", "");
        H.SetHeader("Expires", "");
      }else{
        H.SetHeader("Cache-Control", "no-store");
      }
      H.SetBody("");
      H.SendResponse("204", "No content", myConn);
      responded = true;
      return;
    }

    if (req.url.find("hls") == std::string::npos) {
      onFail("HLS handler active, but this is not a HLS URL. Eh... What...?");
      return;
    }

    initialize();
    if (!keepGoing()){return;}

    if (HTTP::URL(req.url).getExt().substr(0, 3) != "m3u") {
      std::string tmpStr = req.getUrl();
      if (tmpStr.find('/', 5) == std::string::npos){
        tmpStr = "";
      }else{
        tmpStr.erase(0, tmpStr.find('/', 5));
      }
      uint64_t from;
      if (sscanf(tmpStr.c_str(), "/%zu_%zu/%" PRIu64 "_%" PRIu64 ".ts", &vidTrack, &audTrack, &from, &until) != 4){
        if (sscanf(tmpStr.c_str(), "/%zu/%" PRIu64 "_%" PRIu64 ".ts", &vidTrack, &from, &until) != 3) {
          MEDIUM_MSG("Could not parse URL: %s", H.getUrl().c_str());
          H.SetBody("The HLS URL wasn't understood - what did you want, exactly?\n");
          myConn.SendNow(H.BuildResponse("404", "URL mismatch"));
          return;
        }
        userSelect.clear();
        userSelect[vidTrack].reload(streamName, vidTrack);
        if (M.getType(vidTrack) == "video"){targetParams["video"] = JSON::Value(vidTrack).asString();}
        if (M.getType(vidTrack) == "audio"){targetParams["audio"] = JSON::Value(vidTrack).asString();}
      }else{
        userSelect.clear();
        userSelect[vidTrack].reload(streamName, vidTrack);
        userSelect[audTrack].reload(streamName, audTrack);
        targetParams["video"] = JSON::Value(vidTrack).asString();
        targetParams["audio"] = JSON::Value(audTrack).asString();
      }
      targetParams["meta"] = "none";
      targetParams["subtitle"] = "none";

      std::set<size_t> vTrks = M.getValidTracks(true);
      if (!vTrks.count(vidTrack)) {
        H.SetBody("Track not valid.\n");
        myConn.SendNow(H.BuildResponse("404", "Track not valid"));
        WARN_MSG("Requested invalid track ID %zu", vidTrack);
        return;
      }
      if (M.getLive() && from < M.getFirstms(vidTrack)) {
        H.SetBody("The requested fragment is no longer kept in memory on the server and cannot be "
                  "served.\n");
        myConn.SendNow(H.BuildResponse("404", "Fragment out of range"));
        WARN_MSG("Fragment @ %" PRIu64 " too old", from);
        return;
      }

      H.SetHeader("Content-Type", "video/mp2t");
      if (!(Comms::tknMode & 0x04) || config->getOption("chunkpath")){
        H.SetHeader("Cache-Control",
                    "public, max-age=" +
                        JSON::Value(M.getDuration(getMainSelectedTrack()) / 1000).asString() +
                        ", immutable");
        H.SetHeader("Pragma", "");
        H.SetHeader("Expires", "");
      }else{
        H.SetHeader("Cache-Control", "no-store");
      }
      if (headersOnly) {
        H.SendResponse("200", "OK", myConn);
        responded = true;
        return;
      }

      if (useCache) {
        cacheName = "hls_" + std::to_string(from) + '_' + std::to_string(until);
        for (auto it : userSelect) cacheName += '_' + std::to_string(it.first);
        cacheName += '+' + M.getUUID();
        IPC::sharedPage mappedFile(Cache::cacheRead(cacheName));

        // Segment is already in the cache, read it and get ready to request the next segment
        if (mappedFile) {
          H.SetHeader("Content-Length", mappedFile.len);
          H.StartResponse(req, myConn);
          H.Chunkify(mappedFile.mapped, mappedFile.len, myConn);
          H.Chunkify(0, 0, myConn);

          parseData = false;
          wantRequest = true;
          cacheName.clear();
          return;
        }
        // cacheName is now set; which is an implicit request to cache the next segment
        requestedAt = Util::bootMS();
      }

      H.StartResponse(req, myConn, true);
      responded = true;
      // we assume whole fragments - but timestamps may be altered at will
      uint32_t fragIndice = M.getFragmentIndexForTime(vidTrack, from);
      contPAT = fragIndice; // PAT continuity counter
      contPMT = fragIndice; // PMT continuity counter
      contSDT = fragIndice; // SDT continuity counter
      packCounter = 0;
      parseData = true;
      wantRequest = false;

      seek(from);
      ts_from = from;
    } else {
      initialize();
      initialSeek(true);
      std::string request = req.url.substr(req.url.find("/", 5) + 1);
      H.SetHeader("Content-Type", "application/vnd.apple.mpegurl");
      if (!M.getValidTracks().size()){
        H.SendResponse("404", "Not online or found", myConn);
        return;
      }
      if (headersOnly) {
        H.SendResponse("200", "OK", myConn);
        return;
      }
      std::string manifest;
      if (request.find("/") == std::string::npos){
        manifest = liveIndex();
        if (manifest == ""){
          onFail("No HLS compatible tracks found");
          return;
        }
      }else{
        size_t idx = atoi(request.substr(0, request.find("/")).c_str());
        if (!M.getValidTracks().count(idx)){
          H.SendResponse("404", "No corresponding track found", myConn);
          return;
        }
        if (config->getString("chunkpath").size()){
          HTTP::URL base(reqUrl);
          base = base.link("./");
          HTTP::URL chunkPath = base.link(config->getString("chunkpath") + base.path);
          manifest = liveIndex(idx, "", chunkPath.getLinkFrom(base));
        }else{
          std::string tknStr;
          if (tkn.size() && Comms::tknMode & 0x04){tknStr = "?tkn=" + tkn;}
          manifest = liveIndex(idx, tknStr);
        }
      }
      H.SetBody(manifest);
      H.SendResponse("200", "OK", myConn);
    }
  }

  void OutHLS::sendNext(){
    // First check if we need to stop.
    if (thisPacket.getTime() >= until){
      stop();
      wantRequest = true;
      parseData = false;

      // Ensure alignment of contCounters, to prevent discontinuities.
      for (std::map<size_t, uint16_t>::iterator it = contCounters.begin(); it != contCounters.end(); it++){
        if (it->second % 16 != 0){
          packData.clear();
          packData.setPID(it->first);
          packData.addStuffing();
          while (it->second % 16 != 0){
            packData.setContinuityCounter(++it->second);
            sendTS(packData.checkAndGetBuffer());
          }
          packData.clear();
        }
      }

      // Write to cache if a name is set, also record how long it took for the request to be fulfilled
      if (cacheName.size()) {
        uint32_t genTime = Util::bootMS() - requestedAt;
        uint64_t expiry = M.getVod() ? 0 : Util::unixMS() + std::max<uint64_t>(60, 1.5 * M.getBufferWindow());
        Cache::cacheWrite(cacheName, H.body, genTime, streamName, expiry);
        cacheName.clear();
        requestedAt = Util::bootMS();
      }

      // Signal end of data
      H.Chunkify("", 0, myConn);
      H.Clean();
      return;
    }
    // Invoke the generic TS output sendNext handler
    TSOutput::sendNext();
  }

  void OutHLS::sendTS(const char *tsData, size_t len){H.Chunkify(tsData, len, myConn);}

  void OutHLS::onFail(const std::string &msg, bool critical){
    if (HTTP::URL(reqUrl).getExt().substr(0, 3) != "m3u") {
      HTTPOutput::onFail(msg, critical);
      return;
    }
    // Prevent retrying too quickly
    if (msg == "Stream open failed") { Util::sleep(1000); }
    H.Clean(); // make sure no parts of old requests are left in any buffers
    H.SetHeader("Server", APPIDENT);
    H.setCORSHeaders();
    H.SetHeader("Content-Type", "application/vnd.apple.mpegurl");
    H.SetHeader("Cache-Control", "no-cache");
    H.SetBody("#EXTM3U\r\n#EXT-X-ERROR: " + msg + "\r\n#EXT-X-ENDLIST\r\n");
    H.SendResponse("200", "OK", myConn);
    Output::onFail(msg, critical);
  }
}// namespace Mist
