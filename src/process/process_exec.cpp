#include "process_exec.h"

#include "process.hpp"

#include <mist/procs.h>
#include <mist/util.h>

#include <condition_variable>
#include <iostream>
#include <mutex>
#include <ostream>
#include <sys/stat.h> //for stat
#include <sys/types.h> //for stat
#include <thread>
#include <unistd.h> //for stat

int pipein = -1, pipeout = -1;

std::condition_variable xCV;
std::mutex xMutex;

Util::Config co;
Util::Config conf;

//Stat related stuff
JSON::Value pStat;
JSON::Value & pData = pStat["proc_status_update"]["status"];
std::mutex statsMutex;
uint64_t statSinkMs = 0;
uint64_t statSourceMs = 0;
int64_t bootMsOffset = 0;

uint8_t sinkCommState = COMM_STATUS_ACTSOURCEDNT;

namespace Mist{

  class ProcessSink : public InputEBML{
  public:
    ProcessSink(Util::Config *cfg) : InputEBML(cfg){
      capa["name"] = "MKVExec";
    };
    void getNext(size_t idx = INVALID_TRACK_ID){
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        if (pData["sink_tracks"].size() != userSelect.size()){
          pData["sink_tracks"].null();
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            pData["sink_tracks"].append((uint64_t)it->first);
          }
        }
      }
      InputEBML::getNext(idx);
      if (thisPacket){
        while (!sendFirst && config->is_active) { Util::sleep(50); }
        if (!getFirst){
          packetTimeDiff = sendPacketTime - thisTime;
          getFirst = true;
        } else if (packetTimeDiff < 0 && -packetTimeDiff > thisTime) {
          WARN_MSG("Shifted timestamps by %zums to account for late track addition", -packetTimeDiff - thisTime);
          packetTimeDiff = -thisTime;
        }
        thisTime += packetTimeDiff;
        thisPacket.setTime(thisTime);
        // change packettime
        if (thisTime >= statSinkMs) { statSinkMs = thisTime; }
        if (meta && meta.getBootMsOffset() != bootMsOffset){meta.setBootMsOffset(bootMsOffset);}
      }
    }
    void setInFile(int stdin_val){
      inFile.open(stdin_val);
      streamName = opt["sink"].asString();
      if (!streamName.size()){streamName = opt["source"].asString();}
      Util::streamVariables(streamName, opt["source"].asString());
      Util::setStreamName(opt["source"].asString() + "→" + streamName);
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        pStat["proc_status_update"]["sink"] = streamName;
        pStat["proc_status_update"]["source"] = opt["source"];
        if (streamName != opt["source"].asStringRef()) { sinkCommState = COMM_STATUS_ACTIVE | COMM_STATUS_SOURCE; }
      }
      if (opt.isMember("target_mask") && !opt["target_mask"].isNull() && opt["target_mask"].asString() != ""){
        DTSC::trackValidDefault = opt["target_mask"].asInt();
      } else {
        DTSC::trackValidDefault = TRACK_VALID_EXT_HUMAN | TRACK_VALID_EXT_PUSH;
      }
    }
    bool needsLock(){return false;}
    bool isSingular(){return false;}
    void connStats(Comms::Connections &statComm){
      for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
        if (it->second) { it->second.setStatus(sinkCommState | it->second.getStatus()); }
      }
      InputEBML::connStats(statComm);
    }
  };

  class ProcessSource : public OutEBML{
  public:
    bool isRecording(){return false;}
    ProcessSource(Socket::Connection & c, Util::Config & _cfg, JSON::Value & _capa) : OutEBML(c, _cfg, _capa) {
      meta.ignorePid(getpid());
      capa["name"] = "MKVExec";
      targetParams["keeptimes"] = true;
      realTime = 0;
      subtractTime = 0;
    }
    virtual bool onFinish(){
      if (opt.isMember("exit_unmask") && opt["exit_unmask"].asBool()){
        if (userSelect.size()){
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            INFO_MSG("Unmasking source track %zu" PRIu64, it->first);
            meta.validateTrack(it->first, TRACK_VALID_ALL);
          }
        }
      }
      return OutEBML::onFinish();
    }
    virtual void dropTrack(size_t trackId, const std::string &reason, bool probablyBad = true){
      if (opt.isMember("exit_unmask") && opt["exit_unmask"].asBool()){
        INFO_MSG("Unmasking source track %zu" PRIu64, trackId);
        meta.validateTrack(trackId, TRACK_VALID_ALL);
      }
      OutEBML::dropTrack(trackId, reason, probablyBad);
    }
    void sendHeader(){
      if (opt.isMember("source_mask")) {
        for (std::map<size_t, Comms::Users>::iterator ti = userSelect.begin(); ti != userSelect.end(); ++ti){
          if (ti->first == INVALID_TRACK_ID){continue;}
          INFO_MSG("Masking source track %zu with %zu", ti->first, (size_t)opt["source_mask"].asInt());
          meta.validateTrack(ti->first, meta.trackValid(ti->first) & opt["source_mask"].asInt());
        }
      }
      realTime = 0;
      OutEBML::sendHeader();
    };
    void connStats(uint64_t now, Comms::Connections &statComm){
      for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
        if (it->second){it->second.setStatus(COMM_STATUS_DONOTTRACK | it->second.getStatus());}
      }
      OutEBML::connStats(now, statComm);
    }
    void sendNext(){
      {
        std::lock_guard<std::mutex> guard(statsMutex);
        if (pData["source_tracks"].size() != userSelect.size()){
          pData["source_tracks"].null();
          for (std::map<size_t, Comms::Users>::iterator it = userSelect.begin(); it != userSelect.end(); it++){
            pData["source_tracks"].append((uint64_t)it->first);
          }
        }
      }
      if (thisTime-subtractTime > statSourceMs){statSourceMs = thisTime-subtractTime;}
      needsLookAhead = 0;
      maxSkipAhead = 0;
      if (!sendFirst){
        sendPacketTime = thisPacket.getTime();
        sendFirst = true;
        /*
        uint64_t maxJitter = 1;
        for (std::map<size_t, Comms::Users>::iterator ti = userSelect.begin(); ti !=
        userSelect.end(); ++ti){if (!M.trackValid(ti->first)){continue;
          }// ignore missing tracks
          if (M.getMinKeepAway(ti->first) > maxJitter){
            maxJitter = M.getMinKeepAway(ti->first);
          }
        }
        DTSC::veryUglyJitterOverride = maxJitter;
        */
      }
      bootMsOffset = M.getBootMsOffset();
      OutEBML::sendNext();
    }
  };

  /// check source, sink, source_track, codec, bitrate, flags  and process options.
  bool ProcMKVExec::CheckConfig(){
    // Check generic configuration variables
    if (!opt.isMember("source") || !opt["source"] || !opt["source"].isString()){
      FAIL_MSG("invalid source in config!");
      return false;
    }

    if (!opt.isMember("sink") || !opt["sink"] || !opt["sink"].isString()){
      INFO_MSG("No sink explicitly set, using source as sink");
    }

    return true;
  }

  void ProcMKVExec::Run(){
    int ffer = 2;
    pid_t execd_proc = -1;


    std::string streamName = opt["sink"].asString();
    if (!streamName.size()){streamName = opt["source"].asStringRef();}
    Util::streamVariables(streamName, opt["source"].asStringRef());
    
    //Do variable substitution on command
    std::string tmpCmd = opt["exec"].asStringRef();
    Util::streamVariables(tmpCmd, streamName, opt["source"].asStringRef());

    std::deque<std::string> args;
    Util::shellSplit(tmpCmd, args);

    // exec command
    INFO_MSG("Executing command: %s", tmpCmd.c_str());
    {
      std::unique_lock<std::mutex> lk(xMutex);
      xCV.wait(lk, []() { return conf.is_active && co.is_active; });
      if (opt["source"].asStringRef() == "-") { pipein = STDIN_FILENO; }
      if (streamName == "-") { pipeout = STDOUT_FILENO; }
      execd_proc = Util::Procs::StartPiped(args, &pipein, &pipeout, &ffer);
      if (!execd_proc) { return; }
    }
    xCV.notify_all();

    uint64_t lastProcUpdate = Util::bootSecs();
    {
      std::lock_guard<std::mutex> guard(statsMutex);
      pStat["proc_status_update"]["id"] = getpid();
      pStat["proc_status_update"]["proc"] = "MKVExec";
      pData["ainfo"]["child_pid"] = execd_proc;
      pData["ainfo"]["cmd"] = opt["exec"];
    }
    uint64_t startTime = Util::bootSecs();
    while (conf.is_active && Util::Procs::isRunning(execd_proc)){
      Util::sleep(200);
      if (lastProcUpdate + 5 <= Util::bootSecs()){
        std::lock_guard<std::mutex> guard(statsMutex);
        pData["active_seconds"] = (Util::bootSecs() - startTime);
        pData["ainfo"]["sourceTime"] = statSourceMs;
        pData["ainfo"]["sinkTime"] = statSinkMs;
        Util::sendUDPApi(pStat);
        lastProcUpdate = Util::bootSecs();
      }
    }

    while (Util::Procs::isRunning(execd_proc)){
      INFO_MSG("Stopping process...");
      Util::Procs::StopAll();
      Util::sleep(200);
    }

    INFO_MSG("Closing process clean");
  }
}// namespace Mist

void sinkThread(){
  Mist::ProcessSink in(&co);
  co.getOption("output", true).append("-");

  {
    std::unique_lock<std::mutex> lk(xMutex);
    co.activate();
  }
  xCV.notify_all();
  {
    std::unique_lock<std::mutex> lk(xMutex);
    std::string streamName = Mist::opt["sink"].asString();
    if (!streamName.size()) { streamName = Mist::opt["source"].asString(); }
    xCV.wait(lk, [&]() { return !co.is_active || streamName == "-" || pipeout != -1; });
    if (streamName == "-") { return; }
  }

  MEDIUM_MSG("Running sink thread...");
  in.setInFile(pipeout);
  in.run();

  {
    std::unique_lock<std::mutex> lk(xMutex);
    conf.is_active = false;
  }
  xCV.notify_all();
}

void sourceThread(){
  JSON::Value capa;
  Mist::ProcessSource::init(&conf, capa);
  conf.getOption("streamname", true).append(Mist::opt["source"].c_str());
  conf.getOption("target", true).append("-?audio=all&video=all");
  if (Mist::opt.isMember("track_select")){
    conf.getOption("target", true).append("-?" + Mist::opt["track_select"].asString());
  }
  {
    std::unique_lock<std::mutex> lk(xMutex);
    conf.is_active = true;
  }
  xCV.notify_all();
  {
    std::unique_lock<std::mutex> lk(xMutex);
    xCV.wait(lk, []() { return !conf.is_active || (Mist::opt["source"].asStringRef() != "-" && pipein != -1); });
  }
  if (Mist::opt["source"].asStringRef() == "-") { return; }

  Socket::Connection c(pipein, 0);
  Mist::ProcessSource out(c, conf, capa);

  MEDIUM_MSG("Running source thread...");
  out.run();

  {
    std::unique_lock<std::mutex> lk(xMutex);
    co.is_active = false;
  }
  xCV.notify_all();
}

int main(int argc, char *argv[]){
  DTSC::trackValidMask = TRACK_VALID_INT_PROCESS;
  Util::Config config(argv[0]);
  Util::Config::binaryType = Util::PROCESS;
  JSON::Value capa;

  {
    JSON::Value opt;
    opt["arg"] = "string";
    opt["default"] = "-";
    opt["arg_num"] = 1;
    opt["help"] = "JSON configuration, or - (default) to read from stdin";
    config.addOption("configuration", opt);
    opt.null();
    opt["long"] = "json";
    opt["short"] = "j";
    opt["help"] = "Output connector info in JSON format, then exit.";
    opt["value"].append(0);
    config.addOption("json", opt);
  }

  capa["codecs"][0u][0u].append("H264");
  capa["codecs"][0u][0u].append("HEVC");
  capa["codecs"][0u][0u].append("VP8");
  capa["codecs"][0u][0u].append("VP9");
  capa["codecs"][0u][0u].append("theora");
  capa["codecs"][0u][0u].append("MPEG2");
  capa["codecs"][0u][0u].append("AV1");
  capa["codecs"][0u][1u].append("AAC");
  capa["codecs"][0u][1u].append("vorbis");
  capa["codecs"][0u][1u].append("opus");
  capa["codecs"][0u][1u].append("PCM");
  capa["codecs"][0u][1u].append("ALAW");
  capa["codecs"][0u][1u].append("ULAW");
  capa["codecs"][0u][1u].append("MP2");
  capa["codecs"][0u][1u].append("MP3");
  capa["codecs"][0u][1u].append("FLOAT");
  capa["codecs"][0u][1u].append("AC3");
  capa["codecs"][0u][1u].append("DTS");
  capa["codecs"][0u][2u].append("+JSON");

  capa["ainfo"]["sinkTime"]["name"] = "Sink timestamp";
  capa["ainfo"]["sourceTime"]["name"] = "Source timestamp";
  capa["ainfo"]["child_pid"]["name"] = "Child process PID";
  capa["ainfo"]["cmd"]["name"] = "Child process command";

  if (!(config.parseArgs(argc, argv))){return 1;}
  if (config.getBool("json")){

    capa["name"] = "MKVExec";
    capa["hrn"] = "Executable: Matroska In/Out";
    capa["desc"] = "Pipe MKV in, expect MKV out. You choose the executable in between yourself.";
    addGenericProcessOptions(capa);
    {
      JSON::Value & genopts = capa["optional"]["general_process_options"]["options"];

      genopts["track_select"]["name"] = "Source selector(s)";
      genopts["track_select"]["help"] = "What tracks to select for the input. Defaults to audio=all&video=all.";
      genopts["track_select"]["type"] = "string";
      genopts["track_select"]["validate"][0u] = "track_selector";
      genopts["track_select"]["default"] = "audio=all&video=all";
      genopts["track_select"]["sort"] = "a";

      genopts["sink"]["name"] = "Target stream";
      genopts["sink"]["help"] =
        "What stream the encoded track should be added to. Defaults to source stream. May contain variables.";
      genopts["sink"]["type"] = "string";
      genopts["sink"]["validate"][0u] = "streamname_with_wildcard_and_variables";
      genopts["sink"]["sort"] = "b";

      genopts["source_mask"]["name"] = "Source track mask";
      genopts["source_mask"]["help"] = "What internal processes should have access to the source track(s)";
      genopts["source_mask"]["type"] = "select";
      genopts["source_mask"]["select"][0u][0u] = 255;
      genopts["source_mask"]["select"][0u][1u] = "Everything";
      genopts["source_mask"]["select"][1u][0u] = 4;
      genopts["source_mask"]["select"][1u][1u] = "Processing tasks (not viewers, not pushes)";
      genopts["source_mask"]["select"][2u][0u] = 6;
      genopts["source_mask"]["select"][2u][1u] = "Processing and pushing tasks (not viewers)";
      genopts["source_mask"]["select"][3u][0u] = 5;
      genopts["source_mask"]["select"][3u][1u] = "Processing and viewer tasks (not pushes)";
      genopts["source_mask"]["default"] = "Keep original value";
      genopts["source_mask"]["sort"] = "c";

      genopts["target_mask"]["name"] = "Output track mask";
      genopts["target_mask"]["help"] = "What internal processes should have access to the output track(s)";
      genopts["target_mask"]["type"] = "select";
      genopts["target_mask"]["select"][0u][0u] = 255;
      genopts["target_mask"]["select"][0u][1u] = "Everything";
      genopts["target_mask"]["select"][1u][0u] = 1;
      genopts["target_mask"]["select"][1u][1u] = "Viewer tasks (not processing, not pushes)";
      genopts["target_mask"]["select"][2u][0u] = 2;
      genopts["target_mask"]["select"][2u][1u] = "Pushing tasks (not processing, not viewers)";
      genopts["target_mask"]["select"][3u][0u] = 4;
      genopts["target_mask"]["select"][3u][1u] = "Processing tasks (not pushes, not viewers)";
      genopts["target_mask"]["select"][4u][0u] = 3;
      genopts["target_mask"]["select"][4u][1u] = "Viewer and pushing tasks (not processing)";
      genopts["target_mask"]["select"][5u][0u] = 5;
      genopts["target_mask"]["select"][5u][1u] = "Viewer and processing tasks (not pushes)";
      genopts["target_mask"]["select"][6u][0u] = 6;
      genopts["target_mask"]["select"][6u][1u] = "Pushing and processing tasks (not viewers)";
      genopts["target_mask"]["select"][7u][0u] = 0;
      genopts["target_mask"]["select"][7u][1u] = "Nothing";
      genopts["target_mask"]["default"] = "Keep original value";
      genopts["target_mask"]["sort"] = "d";

      genopts["exit_unmask"]["name"] = "Undo masks on process exit/fail";
      genopts["exit_unmask"]["help"] = "If/when the process exits or fails, the masks for input tracks will be reset "
                                       "to defaults. (NOT to previous value, but to defaults!)";
      genopts["exit_unmask"]["default"] = false;
      genopts["exit_unmask"]["sort"] = "e";
    }

    capa["required"]["exec"]["name"] = "Executable";
    capa["required"]["exec"]["help"] = "What to executable to run on the stream data";
    capa["required"]["exec"]["type"] = "string";

    std::cout << capa.toString() << std::endl;
    return -1;
  }

  Util::redirectLogsIfNeeded();

  // read configuration
  if (config.getString("configuration") != "-") {
    Mist::opt.fromString(config.getString("configuration"));
  } else {
    INFO_MSG("Reading configuration from standard input");
    Mist::opt.fromStream(std::cin);
  }

  // check config for generic options
  Mist::ProcMKVExec Enc;
  if (!Enc.CheckConfig()){
    FAIL_MSG("Error config syntax error!");
    return 1;
  }

  // stream which connects to input
  std::thread source(sourceThread);

  // needs to pass through encoder to outputEBML
  std::thread sink(sinkThread);

  co.is_active = true;

  // run process
  Enc.Run();

  {
    std::unique_lock<std::mutex> lk(xMutex);
    co.is_active = false;
    conf.is_active = false;
  }
  xCV.notify_all();


  source.join();
  HIGH_MSG("source thread joined");

  sink.join();
  HIGH_MSG("sink thread joined")


  return 0;
}
