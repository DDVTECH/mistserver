#include "controller_statistics.h"

#include "controller_api.h"
#include "controller_capabilities.h"
#include "controller_push.h"
#include "controller_storage.h"

#include <mist/bitfields.h>
#include <mist/config.h>
#include <mist/dtsc.h>
#include <mist/procs.h>
#include <mist/shared_memory.h>
#include <mist/stream.h>
#include <mist/triggers.h>
#include <mist/url.h>

#include <cstdio>
#include <fstream>
#include <signal.h>
#include <sstream>
#include <sys/statvfs.h> //for fstatvfs

#ifndef KILL_ON_EXIT
#define KILL_ON_EXIT false
#endif

// These are used to store "clients" field requests in a bitfield for speedup.
#define STAT_CLI_HOST 0x1
#define STAT_CLI_STREAM 0x2
#define STAT_CLI_PROTO 0x4
#define STAT_CLI_CONNTIME 0x8
#define STAT_CLI_POSITION 0x10
#define STAT_CLI_DOWN 0x20
#define STAT_CLI_UP 0x40
#define STAT_CLI_BPS_DOWN 0x80
#define STAT_CLI_BPS_UP 0x100
#define STAT_CLI_SESSID 0x200
#define STAT_CLI_PKTCOUNT 0x400
#define STAT_CLI_PKTLOST 0x800
#define STAT_CLI_PKTRETRANSMIT 0x1000
#define STAT_CLI_PKTRECOVER 0x2000
#define STAT_CLI_RTT 0x4000
#define STAT_CLI_LATENCY 0x8000
#define STAT_CLI_TAGS 0x10000
#define STAT_CLI_ALL 0xFFFFFF
// These are used to store "totals" field requests in a bitfield for speedup.
#define STAT_TOT_CLIENTS 0x1
#define STAT_TOT_BPS_DOWN 0x2
#define STAT_TOT_BPS_UP 0x4
#define STAT_TOT_INPUTS 0x8
#define STAT_TOT_OUTPUTS 0x10
#define STAT_TOT_PERCLOST 0x20
#define STAT_TOT_PERCRETRANS 0x40
#define STAT_TOT_PERCRECOVER 0x80
#define STAT_TOT_ALL 0xFF

// Mapping of sessId -> session statistics
std::map<std::string, Controller::statSession> sessions;

std::map<std::string, Controller::triggerLog> Controller::triggerStats; ///< Holds prometheus stats for trigger executions
bool Controller::killOnExit = KILL_ON_EXIT;
std::recursive_mutex statsMutex;
uint64_t Controller::statDropoff = 0;

char noBWCountMatches[1717];
uint64_t bwLimit = 128 * 1024 * 1024; // gigabit default limit

class tagQueueItem{
  public:
    uint64_t lastChange;
    std::set<std::string> tags;
    tagQueueItem(){
      lastChange = Util::bootSecs();
    }
    tagQueueItem(const std::string & initialTag){
      lastChange = Util::bootSecs();
      tags.insert(initialTag);
    }
    void add(const std::string & newTag){
      lastChange = Util::bootSecs();
      tags.insert(newTag);
    }
    void remove(const std::string & delTag){
      lastChange = Util::bootSecs();
      tags.erase(delTag);
      if (!tags.size()){lastChange = 0;}
    }
};

std::map<std::string, tagQueueItem> tagQueue;

const char nullAddress[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static Controller::statLog emptyLogEntry = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, "", nullAddress, ""};
bool notEmpty(const Controller::statLog & dta){
  return dta.time || dta.firstActive || dta.lastSecond || dta.down || dta.up || dta.streamName.size() || dta.connectors.size();
}

// For server-wide totals. Local to this file only.
struct streamTotals{
  uint64_t upBytes;
  uint64_t downBytes;
  uint64_t upBytes_in;
  uint64_t downBytes_in;
  uint64_t upBytes_out;
  uint64_t downBytes_out;
  uint64_t inputs;
  uint64_t outputs;
  uint64_t viewers;
  uint64_t unspecified;
  uint64_t currIns;
  uint64_t currOuts;
  uint64_t currViews;
  uint64_t currUnspecified;
  uint64_t currSessions;
  uint8_t status;
  uint64_t viewSeconds;
  uint64_t packSent;
  uint64_t packLoss;
  uint64_t packRetrans;
  uint64_t packRecover;
  uint64_t packSent_in;
  uint64_t packLoss_in;
  uint64_t packRetrans_in;
  uint64_t packRecover_in;
  uint64_t packSent_out;
  uint64_t packLoss_out;
  uint64_t packRetrans_out;
  uint64_t packRecover_out;
  uint16_t rtt;
  uint16_t rtt_in;
  uint16_t rtt_out;
  uint16_t latency_in;
  uint16_t latency_out;
  uint16_t rtt_count;
  uint16_t rtt_in_count;
  uint16_t rtt_out_count;
  uint16_t latency_in_count;
  uint16_t latency_out_count;
  std::set<std::string> tags;
};

Comms::Sessions statComm;
bool statCommActive = false;
// Global server wide statistics
static uint64_t servUpBytes = 0;
static uint64_t servDownBytes = 0;
static uint64_t servUpOtherBytes = 0;
static uint64_t servDownOtherBytes = 0;
static uint64_t servInputs = 0;
static uint64_t servUnspecified = 0;
static uint64_t servOutputs = 0;
static uint64_t servViewers = 0;
static uint64_t servSeconds = 0;
static uint64_t servPackSent = 0;
static uint64_t servPackLoss = 0;
static uint64_t servPackRetrans = 0;
static uint64_t servPackRecover = 0;
// Total time watched for all sessions which are no longer active
static uint64_t viewSecondsTotal = 0;
// Mapping of streamName -> summary of stream-wide statistics
static std::map<std::string, struct streamTotals> streamStats;

// If streamName does not exist yet in streamStats, create and init an entry for it
static void createEmptyStatsIfNeeded(const std::string & streamName){
  if (streamStats.count(streamName)){return;}
  streamTotals & sT = streamStats[streamName];
  sT.upBytes = 0;
  sT.downBytes = 0;
  sT.upBytes_in = 0;
  sT.downBytes_in = 0;
  sT.upBytes_out = 0;
  sT.downBytes_out = 0;
  sT.inputs = 0;
  sT.outputs = 0;
  sT.viewers = 0;
  sT.unspecified = 0;
  sT.currIns = 0;
  sT.currOuts = 0;
  sT.currUnspecified = 0;
  sT.currSessions = 0;
  sT.currViews = 0;
  sT.status = 0;
  sT.viewSeconds = 0;
  sT.packSent = 0;
  sT.packLoss = 0;
  sT.packRetrans = 0;
  sT.packRecover = 0;
  sT.packSent_in = 0;
  sT.packLoss_in = 0;
  sT.packRetrans_in = 0;
  sT.packRecover_in = 0;
  sT.packSent_out = 0;
  sT.packLoss_out = 0;
  sT.packRetrans_out = 0;
  sT.packRecover_out = 0;
  sT.rtt = 0;
  sT.rtt_in = 0;
  sT.rtt_out = 0;
  sT.latency_in = 0;
  sT.latency_out = 0;
  sT.rtt_count = 0;
  sT.rtt_in_count = 0;
  sT.rtt_out_count = 0;
  sT.latency_in_count = 0;
  sT.latency_out_count = 0;
}

/// Convert bandwidth config into memory format
void Controller::updateBandwidthConfig(){
  size_t offset = 0;
  bwLimit = 128 * 1024 * 1024; // gigabit default limit
  memset(noBWCountMatches, 0, 1717);
  if (Storage.isMember("bandwidth")){
    if (Storage["bandwidth"].isMember("limit")){bwLimit = Storage["bandwidth"]["limit"].asInt();}
    if (Storage["bandwidth"].isMember("exceptions")){
      jsonForEach(Storage["bandwidth"]["exceptions"], j){
        std::string newbins = Socket::getBinForms(j->asStringRef());
        if (offset + newbins.size() < 1700){
          memcpy(noBWCountMatches + offset, newbins.data(), newbins.size());
          offset += newbins.size();
        }
      }
    }
  }
}

/// This function is ran whenever a stream becomes active.
void Controller::streamStarted(std::string stream){
  INFO_MSG("Stream %s became active", stream.c_str());
  {
    streamTotals & sT = streamStats[stream];
    JSON::Value strCnf = Util::getStreamConfig(stream);
    if (strCnf.isMember("tags")){
      jsonForEachConst(strCnf["tags"], it){
        sT.tags.insert(it->asString());
      }
      INFO_MSG("Applied %" PRIu32 " tags to stream %s from config",strCnf["tags"].size() , stream.c_str());
    }
    if (tagQueue.count(stream)){
      tagQueueItem & q = tagQueue[stream];
      for (std::set<std::string>::iterator it = q.tags.begin(); it != q.tags.end(); ++it){
        sT.tags.insert(*it);
      }
      INFO_MSG("Applied %zu tags to stream %s retroactively",q.tags.size() , stream.c_str());
      tagQueue.erase(stream);
    }
  }
  Controller::doAutoPush(stream);
}

/// This function is ran whenever a stream becomes active.
void Controller::streamStopped(std::string stream){
  INFO_MSG("Stream %s became inactive", stream.c_str());
}

/// Invalidates all current sessions for the given streamname
/// Updates the session cache, afterwards.
void Controller::sessions_invalidate(const std::string &streamname){
  if (!statCommActive){
    FAIL_MSG("In shutdown procedure - cannot invalidate sessions.");
    return;
  }
  unsigned int sessCount = 0;
  // Find all matching streams in statComm
  for (size_t i = 0; i < statComm.recordCount(); i++){
    if (statComm.getStatus(i) == COMM_STATUS_INVALID || (statComm.getStatus(i) & COMM_STATUS_DISCONNECT)){continue;}
    if (statComm.getStream(i) == streamname){
      sessCount++;
      // Re-trigger USER_NEW trigger for this session
      kill(statComm.getPid(i), SIGUSR1);
    }
  }
  INFO_MSG("Invalidated %u session(s) for stream %s", sessCount, streamname.c_str());
}

/// Shuts down all current sessions for the given streamname
/// Updates the session cache, afterwards. (if any action was taken)
void Controller::sessions_shutdown(JSON::Iter &i){
  if (i->isArray() || i->isObject()){
    jsonForEach(*i, it){sessions_shutdown(it);}
    return;
  }
  if (i->isString()){
    sessions_shutdown(i.key(), i->asStringRef());
    return;
  }
  // not handled, ignore
}

/// Shuts down the given session
void Controller::sessId_shutdown(const std::string &sessId){
  if (!statCommActive){
    FAIL_MSG("In controller shutdown procedure - cannot shutdown sessions.");
    return;
  }
  killConnections(sessId);
  INFO_MSG("Shut down session with session ID %s", sessId.c_str());
}

/// Invalidates the given session
void Controller::sessId_invalidate(const std::string & sessId) {
  if (!statCommActive) {
    FAIL_MSG("In controller shutdown procedure - cannot invalidate sessions.");
    return;
  }
  // Find a matching stream in statComm with a matching sessID and kill it
  for (size_t i = 0; i < statComm.recordCount(); i++) {
    if (statComm.getStatus(i) == COMM_STATUS_INVALID || (statComm.getStatus(i) & COMM_STATUS_DISCONNECT)) { continue; }
    if (statComm.getSessId(i) == sessId) {
      uint32_t pid = statComm.getPid(i);
      if (pid > 1) {
        // Re-trigger USER_NEW trigger for this session
        kill(pid, SIGUSR1);
        INFO_MSG("Invalidating PID %" PRIu32, pid);
      }
    }
  }
  INFO_MSG("Invalidated session with session ID %s", sessId.c_str());
}

///Checks if the given stream is matched by the given matchString.
///Currently checks exact matches, wildcard matches (when ending in '+') and tag matches (when starting with '#')
bool Controller::streamMatches(const std::string &stream, const std::string &matchString){
  //Exact match check
  if (stream == matchString){return true;}
  //Wildcard match, when ending in '+'
  if (*matchString.rbegin() == '+' && stream.substr(0, matchString.size()) == matchString){return true;}
  if (matchString[0] == '#'){
    const std::string tag = matchString.substr(1);
    std::lock_guard<std::recursive_mutex> guard(statsMutex);
    // Stream has stats? Check tag list in stats.
    std::map<std::string, struct streamTotals>::iterator s = streamStats.find(stream);
    if (s != streamStats.end()) {
      return s->second.tags.count(tag);
      // We always return, even if not found, since stats entries are always authoritative.
    }
    // Tag is queued? Return true. Not found? Continue.
    if (tagQueue.count(stream) && tagQueue[stream].tags.count(tag)) { return true; }
    // Stream has persistent tags? True if tag present in that list.
    if (Storage["streams"].isMember(stream) && Storage["streams"][stream].isMember("tags")) {
      jsonForEachConst (Storage["streams"][stream]["tags"], tagIt) {
        if (tagIt->asStringRef() == tag) { return true; }
      }
    }
  }
  return false;//fallback response
}

/// Retrieves a copy of the stream's tags
std::set<std::string> Controller::stream_tags(const std::string &stream){
  std::lock_guard<std::recursive_mutex> guard(statsMutex);
  if (!streamStats.count(stream)){return std::set<std::string>();}
  return streamStats[stream].tags;
}

/// Tags the given stream
bool Controller::stream_tag(const std::string &stream, const std::string &tag){
  if (!statCommActive){
    FAIL_MSG("In controller shutdown procedure - cannot tag streams.");
    return false;
  }
  std::lock_guard<std::recursive_mutex> guard(statsMutex);
  if (!streamStats.count(stream)){
    INFO_MSG(
      "Cannot tag stream '%s' with '%s': stream is not currently active -> adding to tag queue",
      stream.c_str(), tag.c_str());

    tagQueue[stream].add(tag);
    return false;
  }
  streamStats[stream].tags.insert(tag);
  return true;
}

/// Untags the given stream
bool Controller::stream_untag(const std::string &stream, const std::string &tag){
  if (!statCommActive){
    FAIL_MSG("In controller shutdown procedure - cannot tag streams.");
    return false;
  }
  std::lock_guard<std::recursive_mutex> guard(statsMutex);
  if (!streamStats.count(stream)){
    // If a tag was queued, remove matching tag (if any)
    if (tagQueue.count(stream)){
      tagQueue[stream].remove(tag);
      // And also clean up the entry if it is now empty
      if (!tagQueue[stream].lastChange){tagQueue.erase(stream);}
      return true;
    }
    FAIL_MSG("Cannot untag stream '%s' with '%s': stream is not currently active", stream.c_str(), tag.c_str());
    return false;
  }
  streamStats[stream].tags.erase(tag);
  return true;
}

/// Tags the given session
void Controller::sessId_tag(const std::string & sessId, const std::string & tag) {
  if (!statCommActive) {
    FAIL_MSG("In controller shutdown procedure - cannot tag sessions.");
    return;
  }
  if (sessions.count(sessId)) {
    sessions[sessId].tags.insert(tag);
    return;
  }
  if (tag.substr(0, 3) != "UA:") { WARN_MSG("Session %s not found - cannot tag with %s", sessId.c_str(), tag.c_str()); }
}

/// Untags the given session
void Controller::sessId_untag(const std::string & sessId, const std::string & tag) {
  if (!statCommActive) {
    FAIL_MSG("In controller shutdown procedure - cannot tag sessions.");
    return;
  }
  if (sessions.count(sessId)) {
    statSession & S = sessions[sessId];
    if (S.tags.count(tag)) {
      S.tags.erase(tag);
      return;
    }
    WARN_MSG("Session %s does not have the %s tag, cannot untag", sessId.c_str(), tag.c_str());
  }
  WARN_MSG("Session %s not found - cannot untag %s", sessId.c_str(), tag.c_str());
}

/// Shuts down sessions with the given tag set
/// Updates the session cache, afterwards.
void Controller::tag_shutdown(const std::string &tag){
  if (!statCommActive){
    FAIL_MSG("In controller shutdown procedure - cannot shutdown sessions.");
    return;
  }
  unsigned int sessCount = 0;
  std::lock_guard<std::recursive_mutex> guard(statsMutex);
  for (std::map<std::string, statSession>::iterator it = sessions.begin(); it != sessions.end(); it++){
    if (it->second.tags.count(tag)){
      sessCount++;
      killConnections(it->first);
    }
  }
  INFO_MSG("Shut down %u session(s) for tag %s", sessCount, tag.c_str());
}

/// Shuts down all current sessions for the given streamname
/// Updates the session cache, afterwards.
void Controller::sessions_shutdown(const std::string &streamname, const std::string &protocol){
  if (!statCommActive){
    FAIL_MSG("In controller shutdown procedure - cannot shutdown sessions.");
    return;
  }
  unsigned int sessCount = 0;
  std::lock_guard<std::recursive_mutex> guard(statsMutex);
  // Find all matching streams in statComm and get their sessId
  for (size_t i = 0; i < statComm.recordCount(); i++){
    if (statComm.getStatus(i) == COMM_STATUS_INVALID || (statComm.getStatus(i) & COMM_STATUS_DISCONNECT)){continue;}
    if ((!streamname.size() || statComm.getStream(i) == streamname) &&
      (!protocol.size() || statComm.hasConnector(i, protocol))){
      uint32_t pid = statComm.getPid(i);
      sessCount++;
      if (pid > 1){
        Util::Procs::Stop(pid);
        INFO_MSG("Killing PID %" PRIu32, pid);
      }
    }
  }
  INFO_MSG("Shut down %u sessions for stream %s/%s", sessCount,
           streamname.c_str(), protocol.c_str());
}

static bool shiftWrites = true;
static bool firstRun = true;

void Controller::initStats() {
  statComm.reload(true);
  statCommActive = true;
  shiftWrites = true;
  firstRun = true;
}

void Controller::deinitStats() {
  statCommActive = false;
  if (Util::Config::is_restarting) {
    statComm.setMaster(false);
  } else {
    if (Controller::killOnExit) {
      WARN_MSG("Killing all connected clients to force full shutdown");
      statComm.finishAll();
    }
  }
}

/// This function runs as a thread and roughly once per second retrieves
/// statistics from all connected clients, as well as wipes
/// old statistics that have disconnected over 10 minutes ago.
size_t Controller::runStats() {
  {
    std::lock_guard<std::mutex> guard(Controller::configMutex);
    std::lock_guard<std::recursive_mutex> guard2(statsMutex);
    // parse current users
    statLeadIn();
    COMM_LOOP(statComm, statOnActive(id), statOnDisconnect(id));
    statLeadOut();

    if (firstRun) {
      firstRun = false;
      servUpOtherBytes = 0;
      servDownOtherBytes = 0;
      servUpBytes = 0;
      servDownBytes = 0;
      servSeconds = 0;
      servPackSent = 0;
      servPackLoss = 0;
      servPackRetrans = 0;
      servPackRecover = 0;
      for (std::map<std::string, struct streamTotals>::iterator it = streamStats.begin(); it != streamStats.end(); ++it) {
        it->second.upBytes = 0;
        it->second.downBytes = 0;
        it->second.upBytes_in = 0;
        it->second.downBytes_in = 0;
        it->second.upBytes_out = 0;
        it->second.downBytes_out = 0;
        it->second.viewSeconds = 0;
        it->second.packSent = 0;
        it->second.packLoss = 0;
        it->second.packRetrans = 0;
        it->second.packRecover = 0;
        it->second.packSent_in = 0;
        it->second.packLoss_in = 0;
        it->second.packRetrans_in = 0;
        it->second.packRecover_in = 0;
        it->second.packSent_out = 0;
        it->second.packLoss_out = 0;
        it->second.packRetrans_out = 0;
        it->second.packRecover_out = 0;
      }
      Util::RelAccX *strmStats = streamsAccessor();
      if (!strmStats || !strmStats->isReady()) { strmStats = 0; }
      if (strmStats) {
        uint64_t startPos = strmStats->getDeleted();
        uint64_t endPos = strmStats->getEndPos();
        for (uint64_t cPos = startPos; cPos < endPos; ++cPos) {
          std::string strm = strmStats->getPointer("stream", cPos);
          std::string tags = strmStats->getPointer("tags", cPos);
          if (strm.size() && tags.size() && streamStats.count(strm)) {
            INFO_MSG("Restoring stream tags: %s -> %s", strm.c_str(), tags.c_str());
            streamTotals & st = streamStats[strm];
            while (tags.size()) {
              size_t endPos = tags.find(' ');
              if (!endPos) {
                // extra space, ignore
                tags.erase(0, 1);
                continue;
              }
              if (endPos == std::string::npos) { endPos = tags.size(); }
              st.tags.insert(tags.substr(0, endPos));
              if (endPos == tags.size()) { break; }
              tags.erase(0, endPos + 1);
            }
          }
        }
      }
    }
    unsigned int tOut = Util::bootSecs() - STATS_DELAY;
    unsigned int tIn = Util::bootSecs() - STATS_INPUT_DELAY;
    auto oldStreamStats = streamStats;
    if (streamStats.size()) {
      for (auto & it : streamStats) {
        it.second.currViews = 0;
        it.second.currIns = 0;
        it.second.currOuts = 0;
        it.second.currUnspecified = 0;
        it.second.currSessions = 0;
        it.second.rtt = 0;
        it.second.rtt_in = 0;
        it.second.rtt_out = 0;
        it.second.latency_in = 0;
        it.second.latency_out = 0;
        it.second.rtt_count = 0;
        it.second.rtt_in_count = 0;
        it.second.rtt_out_count = 0;
        it.second.latency_in_count = 0;
        it.second.latency_out_count = 0;
      }
    }
    // wipe old statistics and set session type counters
    if (sessions.size()) {
      std::list<std::string> mustWipe;
      // Ensure cutOffPoint is either time of boot or 10 minutes ago, whichever is closer.
      // Prevents wrapping around to high values close to system boot time.
      uint64_t cutOffPoint = Util::bootSecs();
      if (cutOffPoint > STAT_CUTOFF) {
        cutOffPoint -= STAT_CUTOFF;
      } else {
        cutOffPoint = 0;
      }
      for (auto & it : sessions) {
        std::string strm = it.second.getStreamName();
        if (strm.size()) { streamStats[strm].currSessions++; }
        // This part handles ending sessions, keeping them in cache for now
        if (it.second.getEnd() < cutOffPoint) {
          viewSecondsTotal += it.second.getConnTime();
          mustWipe.push_back(it.first);
          // Don't count this session as a viewer
          continue;
        }
        if (strm.size()) {
          streamTotals & ss = streamStats[it.second.getStreamName()];
          // Recount input, output and viewer type sessions
          switch (it.second.getSessType()) {
            case SESS_UNSET: break;
            case SESS_VIEWER:
              if (it.second.hasDataFor(tOut)) {
                ss.currViews++;
                if (it.second.getRTT()) {
                  ss.rtt += it.second.getRTT();
                  ss.rtt_out += it.second.getRTT();
                  ss.rtt_count++;
                  ss.rtt_out_count++;
                }
                if (it.second.getLatency()) {
                  ss.latency_out += it.second.getLatency();
                  ss.latency_out_count++;
                }
              }
              servSeconds += it.second.getConnTime();
              break;
            case SESS_INPUT:
              if (it.second.hasDataFor(tIn)) {
                ss.currIns++;
                if (it.second.getRTT()) {
                  ss.rtt += it.second.getRTT();
                  ss.rtt_in += it.second.getRTT();
                  ss.rtt_count++;
                  ss.rtt_in_count++;
                }
                if (it.second.getLatency()) {
                  ss.latency_in += it.second.getLatency();
                  ss.latency_in_count++;
                }
              }
              break;
            case SESS_OUTPUT:
              if (it.second.hasDataFor(tOut)) {
                ss.currOuts++;
                if (it.second.getRTT()) {
                  ss.rtt += it.second.getRTT();
                  ss.rtt_out += it.second.getRTT();
                  ss.rtt_count++;
                  ss.rtt_out_count++;
                }
                if (it.second.getLatency()) {
                  ss.latency_out += it.second.getLatency();
                  ss.latency_out_count++;
                }
              }
              break;
            case SESS_UNSPECIFIED:
              if (it.second.hasDataFor(tOut)) { ss.currUnspecified++; }
              break;
          }
        }
      }
      while (mustWipe.size()) {
        sessions.erase(mustWipe.front());
        mustWipe.pop_front();
      }
    }
    Util::RelAccX *strmStats = streamsAccessor();
    if (!strmStats || !strmStats->isReady()) { strmStats = 0; }
    uint64_t strmPos = 0;
    if (strmStats) {
      if (shiftWrites || (strmStats->getEndPos() - strmStats->getDeleted() != streamStats.size())) {
        shiftWrites = true;
        strmPos = strmStats->getEndPos();
      } else {
        strmPos = strmStats->getDeleted();
      }
    }
    std::set<std::string> inactiveStreams;
    if (streamStats.size()) {
      for (auto & it : streamStats) {
        // Ignore blank stream name; these are generic and we don't track stream status for them
        if (it.first.size()) {
          uint8_t newState = Util::getStreamStatus(it.first);
          uint8_t oldState = it.second.status;
          if (newState != oldState) {
            it.second.status = newState;
            if (newState == STRMSTAT_READY) {
              streamStarted(it.first);
            } else {
              if (oldState == STRMSTAT_READY) { streamStopped(it.first); }
            }
          }
          // No active sessions? Mark it as inactive for cleanup.
          if (!it.second.currSessions) { inactiveStreams.insert(it.first); }
        }
        std::string tags;
        if (it.second.tags.size()) {
          for (auto & t : it.second.tags) {
            if (tags.size()) { tags += " "; }
            tags += t;
          }
        }
        if (strmStats) {
          if (shiftWrites) { strmStats->setString("stream", it.first, strmPos); }
          strmStats->setInt("status", it.second.status, strmPos);
          strmStats->setInt("viewers", it.second.currViews, strmPos);
          strmStats->setInt("inputs", it.second.currIns, strmPos);
          strmStats->setInt("outputs", it.second.currOuts, strmPos);
          strmStats->setInt("unspecified", it.second.currUnspecified, strmPos);
          strmStats->setString("tags", tags, strmPos);
          ++strmPos;
        }
        // If stats haven't changed, don't callStreams
        if (oldStreamStats.count(it.first)) {
          streamTotals & O = oldStreamStats[it.first];
          if (O.status == it.second.status && O.currViews == it.second.currViews && O.currIns == it.second.currIns &&
              O.currOuts == it.second.currOuts) {
            continue;
          }
        }
        // Otherwise, do callStreams
        callStreams(it.first, it.second.status, it.second.currViews, it.second.currIns, it.second.currOuts, tags);
      }
    }
    if (tagQueue.size()) {
      bool updatedTagQueue = true;
      while (updatedTagQueue) {
        updatedTagQueue = false;
        for (std::map<std::string, tagQueueItem>::iterator it = tagQueue.begin(); it != tagQueue.end(); ++it) {
          if (it->second.lastChange + 60 < Util::bootSecs()) {
            WARN_MSG("Erasing %zu not-applied tags for offline stream %s since it did not show up for a minute",
                     it->second.tags.size(), it->first.c_str());
            tagQueue.erase(it);
            updatedTagQueue = true;
            break;
          }
        }
      }
    }
    if (strmStats && shiftWrites) {
      shiftWrites = false;
      uint64_t prevEnd = strmStats->getEndPos();
      strmStats->setEndPos(strmPos);
      strmStats->setDeleted(prevEnd);
    }
    while (inactiveStreams.size()) {
      const std::string & streamName = *inactiveStreams.begin();
      const streamTotals & stats = streamStats.at(streamName);
      if (Triggers::shouldTrigger("STREAM_END", streamName)) {
        std::stringstream payload;
        payload << streamName + "\n"
                << stats.downBytes << "\n"
                << stats.upBytes << "\n"
                << stats.viewers << "\n"
                << stats.inputs << "\n"
                << stats.outputs << "\n"
                << stats.viewSeconds;
        Triggers::doTrigger("STREAM_END", payload.str(), streamName);
      }
      streamStats.erase(streamName);
      inactiveStreams.erase(inactiveStreams.begin());
      shiftWrites = true;
    }
  }
  return 1000;
}

/// Gets a complete list of all streams currently in active state, with optional stream matching
/// Stream matching uses Controller::streamMatches internally, thus providing the same matching features.
std::set<std::string> Controller::getActiveStreams(const std::string &prefix){
  std::set<std::string> ret;
  Util::RelAccX *strmStats = streamsAccessor();
  if (!strmStats || !strmStats->isReady()){return ret;}
  uint64_t endPos = strmStats->getEndPos();
  if (prefix.size()){
    for (uint64_t i = strmStats->getDeleted(); i < endPos; ++i){
      if (strmStats->getInt("status", i) != STRMSTAT_READY){continue;}
      const char *S = strmStats->getPointer("stream", i);
      if (streamMatches(S, prefix)){ret.insert(S);}
    }
  }else{
    for (uint64_t i = strmStats->getDeleted(); i < endPos; ++i){
      if (strmStats->getInt("status", i) != STRMSTAT_READY){continue;}
      ret.insert(strmStats->getPointer("stream", i));
    }
  }
  return ret;
}

/// Kills all connection of a given session
/// Assumes the session cache will be updated separately - may not work correctly if this is forgotten!
void Controller::killConnections(std::string sessId){
  if (statCommActive){
    // Find a matching stream in statComm with a matching sessID and kill it
    for (size_t i = 0; i < statComm.recordCount(); i++){
      if (statComm.getStatus(i) == COMM_STATUS_INVALID || (statComm.getStatus(i) & COMM_STATUS_DISCONNECT)){continue;}
      if (statComm.getSessId(i) == sessId){
        uint32_t pid = statComm.getPid(i);
        if (pid > 1){
          Util::Procs::Stop(pid);
          INFO_MSG("Killing PID %" PRIu32, pid);
        }
      }
    }
  }
}

/// Updates the given active connection with new stats data.
void Controller::statSession::update(uint64_t index, Comms::Sessions &statComm){
  if (sessId == ""){
    sessId = statComm.getSessId(index);
  }

  if (sessionType == SESS_UNSET){
    if (sessId[0] == 'I'){
      sessionType = SESS_INPUT;
    }else if (sessId[0] == 'O'){
      sessionType = SESS_OUTPUT;
    }else if (sessId[0] == 'U'){
      sessionType = SESS_UNSPECIFIED;
    }else{
      sessionType = SESS_VIEWER;
    }
  }

  uint64_t prevNow = curData.log.size() ? curData.log.rbegin()->first : 0;
  // only parse last received data, if newer
  if (prevNow > statComm.getNow(index)){return;};
  long long prevDown = getDown();
  long long prevUp = getUp();
  uint64_t prevPktSent = getPktCount();
  uint64_t prevPktLost = getPktLost();
  uint64_t prevPktRetrans = getPktRetransmit();
  uint64_t prevPktRecover = getPktRecover();
  uint64_t prevFirstActive = getFirstActive();
  uint64_t prevConnTime = getConnTime();

  curData.update(statComm, index);
  const std::string& streamName = getStreamName();
  // Export tags to session
  if (tags.size()){
    std::stringstream tagStream;
    for (std::set<std::string>::iterator it = tags.begin(); it != tags.end(); ++it){
      tagStream << "[" << *it << "]";
    }
    statComm.setTags(tagStream.str(), index);
  } else {
    statComm.setTags("", index);
  }
  
  long long currDown = getDown();
  long long currUp = getUp();
  uint64_t currPktSent = getPktCount();
  uint64_t currPktLost = getPktLost();
  uint64_t currPktRetrans = getPktRetransmit();
  uint64_t currPktRecover = getPktRecover();
  uint64_t currConnTime = getConnTime();
  uint64_t secIncr = prevFirstActive ? (currConnTime - prevConnTime) : 0;
  if (currUp - prevUp < 0 || currDown - prevDown < 0){
    INFO_MSG("Negative data usage! %lldu/%lldd (u%lld->%lld) in %s over %s, #%" PRIu64, currUp - prevUp,
             currDown - prevDown, prevUp, currUp, streamName.c_str(), curData.log.rbegin()->second.connectors.c_str(), index);
  }else{
    if (!noBWCount){
      size_t bwMatchOffset = 0;
      noBWCount = 1;
      while (noBWCountMatches[bwMatchOffset + 16] != 0 && bwMatchOffset < 1700){
        if (Socket::matchIPv6Addr(statComm.getHost(index), std::string(noBWCountMatches + bwMatchOffset, 16),
                                  noBWCountMatches[bwMatchOffset + 16])){
          noBWCount = 2;
          break;
        }
        bwMatchOffset += 17;
      }
      if (noBWCount == 2){
        MEDIUM_MSG("Not counting for main bandwidth");
      }else{
        MEDIUM_MSG("Counting connection for main bandwidth");
      }
    }
    if (noBWCount == 2){
      servUpOtherBytes += currUp - prevUp;
      servDownOtherBytes += currDown - prevDown;
    }else{
      servUpBytes += currUp - prevUp;
      servDownBytes += currDown - prevDown;
      servPackSent += currPktSent - prevPktSent;
      servPackLoss += currPktLost - prevPktLost;
      servPackRetrans += currPktRetrans - prevPktRetrans;
      servPackRecover += currPktRecover - prevPktRecover;
    }
  }
  if (!prevFirstActive && streamName.size()){
    createEmptyStatsIfNeeded(streamName);
    switch(sessionType){
      case SESS_INPUT:
        ++servInputs;
        streamStats[streamName].inputs++;
        break;
      case SESS_OUTPUT:
        ++servOutputs;
        streamStats[streamName].outputs++;
        break;
      case SESS_VIEWER:
        ++servViewers;
        streamStats[streamName].viewers++;
        break;
      case SESS_UNSPECIFIED:
        ++servUnspecified;
        streamStats[streamName].unspecified++;
        break;
      case SESS_UNSET:
        break;
    }
  }
  // Only count connections that are countable
  if (noBWCount != 2 && streamName.size()){ 
    createEmptyStatsIfNeeded(streamName);
    streamTotals & sT = streamStats[streamName];
    sT.upBytes += currUp - prevUp;
    sT.downBytes += currDown - prevDown;
    sT.packSent += currPktSent - prevPktSent;
    sT.packLoss += currPktLost - prevPktLost;
    sT.packRetrans += currPktRetrans - prevPktRetrans;
    sT.packRecover += currPktRecover - prevPktRecover;
    if (sessionType == SESS_VIEWER){sT.viewSeconds += secIncr;}
    if (sessionType == SESS_VIEWER || sessionType == SESS_OUTPUT) {
      sT.upBytes_out += currUp - prevUp;
      sT.downBytes_out += currDown - prevDown;
      sT.packSent_out += currPktSent - prevPktSent;
      sT.packLoss_out += currPktLost - prevPktLost;
      sT.packRetrans_out += currPktRetrans - prevPktRetrans;
      sT.packRecover_out += currPktRecover - prevPktRecover;
    }
    if (sessionType == SESS_INPUT) {
      sT.upBytes_in += currUp - prevUp;
      sT.downBytes_in += currDown - prevDown;
      sT.packSent_in += currPktSent - prevPktSent;
      sT.packLoss_in += currPktLost - prevPktLost;
      sT.packRetrans_in += currPktRetrans - prevPktRetrans;
      sT.packRecover_in += currPktRecover - prevPktRecover;
    }
  }
}

Controller::sessType Controller::statSession::getSessType(){
  return sessionType;
}

/// Ends the currently active session by inserting a null datapoint one second after the last datapoint
void Controller::statSession::finish(){
  if (!getFirstActive()){return;}
  uint64_t duration = getEnd() - getFirstActive();
  if (duration < 1){duration = 1;}
  std::stringstream tagStream;
  if (tags.size()){
    for (std::set<std::string>::iterator it = tags.begin(); it != tags.end(); ++it){
      tagStream << "[" << *it << "]";
    }
  }
  const std::string& streamName = getStreamName();
  const std::string& curConnector = getConnectors();
  const std::string& host = getStrHost();
  Controller::logAccess(sessId, streamName, curConnector, host, duration, getUp(),
                        getDown(), tagStream.str());
  if (Controller::accesslog.size()){
    if (Controller::accesslog == "LOG"){
      std::stringstream accessStr;
      accessStr << "Session <" << sessId << "> " << streamName << " (" << curConnector
                << ") from " << host << " ended after " << duration << "s, avg "
                << getUp() / duration / 1024 << "KB/s up " << getDown() / duration / 1024 << "KB/s down.";
      if (tags.size()){accessStr << " Tags: " << tagStream.str();}
      LOG_MSG("ACCS", "%s", accessStr.str().c_str());
    }else{
      static std::ofstream accLogFile;
      static std::string accLogFileName;
      if (accLogFileName != Controller::accesslog || !accLogFile.good()){
        accLogFile.close();
        accLogFile.open(Controller::accesslog.c_str(), std::ios_base::app);
        if (!accLogFile.good()){
          FAIL_MSG("Could not open access log file '%s': %s", Controller::accesslog.c_str(), strerror(errno));
        }else{
          accLogFileName = Controller::accesslog;
        }
      }
      if (accLogFile.good()){
        time_t rawtime;
        struct tm *timeinfo;
        struct tm tmptime;
        char buffer[100];
        time(&rawtime);
        timeinfo = localtime_r(&rawtime, &tmptime);
        strftime(buffer, 100, "%F %H:%M:%S", timeinfo);
        accLogFile << buffer << ", " << sessId << ", " << streamName << ", "
                   << curConnector << ", " << host << ", " << duration << ", "
                   << getUp() / duration / 1024 << ", " << getDown() / duration / 1024 << ", ";
        if (tags.size()){accLogFile << tagStream.str();}
        accLogFile << std::endl;
      }
    }
  }
  tags.clear();
  // Insert null datapoint
  curData.log[curData.log.rbegin()->first + 1] = emptyLogEntry;
}

/// Constructs an empty session
Controller::statSession::statSession(){
  sessionType = SESS_UNSET;
  noBWCount = 0;
  sessId = "";
}

/// Returns the first measured timestamp in this session.
uint64_t Controller::statSession::getStart(){
  if (!curData.log.size()){return 0;}
  return curData.log.begin()->first;
}

/// Returns the last measured timestamp in this session.
uint64_t Controller::statSession::getEnd(){
  if (!curData.log.size()){return 0;}
  return curData.log.rbegin()->first;
}

/// Returns true if there is data for this session at timestamp t.
bool Controller::statSession::hasDataFor(uint64_t t){
  return t >= curData.lowerBound && t <= curData.upperBound + STAT_CUTOFF && curData.log.size();
}

const std::string& Controller::statSession::getSessId(){
  return sessId;
}

uint64_t Controller::statSession::getFirstActive(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.firstActive;
  }
  return 0;
}

const std::string& Controller::statSession::getStreamName(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).streamName; }
  return emptyLogEntry.streamName;
}

const std::string& Controller::statSession::getStreamName(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.streamName;
  }
  return emptyLogEntry.streamName;
}

std::string Controller::statSession::getStrHost(uint64_t t){
  std::string host;
  Socket::hostBytesToStr(getHost(t).data(), 16, host);
  return host;
}

std::string Controller::statSession::getStrHost(){
  std::string host;
  Socket::hostBytesToStr(getHost().data(), 16, host);
  return host;
}

const std::string& Controller::statSession::getHost(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).host; }
  return emptyLogEntry.host;
}

const std::string& Controller::statSession::getHost(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.host;
  }
  return emptyLogEntry.host;
}

const std::string& Controller::statSession::getConnectors(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).connectors; }
  return emptyLogEntry.connectors;
}

const std::string& Controller::statSession::getConnectors(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.connectors;
  }
  return emptyLogEntry.connectors;
}

/// Returns the cumulative connected time for this session at timestamp t.
uint64_t Controller::statSession::getConnTime(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).time; }
  return 0;
}

/// Returns the cumulative connected time for this session.
uint64_t Controller::statSession::getConnTime(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.time;
  }
  return 0;
}

/// Returns the last requested media timestamp for this session at timestamp t.
uint64_t Controller::statSession::getLastSecond(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).lastSecond; }
  return 0;
}

/// Returns the cumulative downloaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getDown(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).down; }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getUp(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).up; }
  return 0;
}

/// Returns the cumulative downloaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getDown(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.down;
  }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getUp(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.up;
  }
  return 0;
}

uint64_t Controller::statSession::getPktCount(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).pktCount; }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getPktCount(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.pktCount;
  }
  return 0;
}

uint64_t Controller::statSession::getPktLost(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).pktLost; }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getPktLost(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.pktLost;
  }
  return 0;
}

uint64_t Controller::statSession::getPktRetransmit(uint64_t t){
  if (hasDataFor(t)) { return curData.getDataFor(t).pktRetransmit; }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getPktRetransmit(){
  if (curData.log.size()){
    return curData.log.rbegin()->second.pktRetransmit;
  }
  return 0;
}

uint64_t Controller::statSession::getPktRecover(uint64_t t) {
  if (hasDataFor(t)) { return curData.getDataFor(t).pktRecover; }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint64_t Controller::statSession::getPktRecover() {
  if (curData.log.size()) { return curData.log.rbegin()->second.pktRecover; }
  return 0;
}

uint16_t Controller::statSession::getRTT(uint64_t t) {
  if (hasDataFor(t)) { return curData.getDataFor(t).rtt; }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint16_t Controller::statSession::getRTT() {
  if (curData.log.size()) { return curData.log.rbegin()->second.rtt; }
  return 0;
}

uint16_t Controller::statSession::getLatency(uint64_t t) {
  if (hasDataFor(t)) { return curData.getDataFor(t).latency; }
  return 0;
}

/// Returns the cumulative uploaded bytes for this session at timestamp t.
uint16_t Controller::statSession::getLatency() {
  if (curData.log.size()) { return curData.log.rbegin()->second.latency; }
  return 0;
}

/// Returns the cumulative downloaded bytes per second for this session at timestamp t.
uint64_t Controller::statSession::getBpsDown(uint64_t t){
  uint64_t aTime = t - 5;
  if (aTime < curData.log.begin()->first){aTime = curData.log.begin()->first;}
  if (t <= aTime){return 0;}
  uint64_t valA = getDown(aTime);
  uint64_t valB = getDown(t);
  return (valB - valA) / (t - aTime);
}

/// Returns the cumulative uploaded bytes per second for this session at timestamp t.
uint64_t Controller::statSession::getBpsUp(uint64_t t){
  uint64_t aTime = t - 5;
  if (aTime < curData.log.begin()->first){aTime = curData.log.begin()->first;}
  if (t <= aTime){return 0;}
  uint64_t valA = getUp(aTime);
  uint64_t valB = getUp(t);
  return (valB - valA) / (t - aTime);
}

/// Returns a reference to the most current data available at timestamp t.
Controller::statLog & Controller::statStorage::getDataFor(uint64_t t) {
  if (!log.size()){
    return emptyLogEntry;
  }
  std::map<uint64_t, statLog>::iterator it = log.upper_bound(t);
  if (it != log.begin()){it--;}
  return it->second;
}

/// This function is called by parseStatistics.
/// It updates the internally saved statistics data.
void Controller::statStorage::update(Comms::Sessions &statComm, size_t index){
  statLog tmp;
  tmp.time = statComm.getTime(index);
  upperBound = statComm.getNow(index);
  if (!log.size() || !log.rbegin()->second.firstActive){
    tmp.firstActive = upperBound;
    lowerBound = upperBound;
  } else{
    tmp.firstActive = log.rbegin()->second.firstActive;
  }
  tmp.lastSecond = statComm.getLastSecond(index);
  tmp.down = statComm.getDown(index);
  tmp.up = statComm.getUp(index);
  tmp.pktCount = statComm.getPacketCount(index);
  tmp.pktLost = statComm.getPacketLostCount(index);
  tmp.pktRetransmit = statComm.getPacketRetransmitCount(index);
  tmp.pktRecover = statComm.getPacketRecoverCount(index);
  tmp.rtt = statComm.getRoundTripTime(index);
  tmp.latency = statComm.getLatency(index);
  tmp.connectors = statComm.getConnector(index);
  tmp.streamName = statComm.getStream(index);
  tmp.host = statComm.getHost(index);
  log[upperBound] = tmp;
  // wipe data older than STAT_CUTOFF seconds
  // Ensure cutOffPoint is either time of boot or 10 minutes ago, whichever is closer.
  // Prevents wrapping around to high values close to system boot time.
  uint64_t cutOffPoint = Util::bootSecs();
  if (cutOffPoint > STAT_CUTOFF){
    cutOffPoint -= STAT_CUTOFF;
  }else{
    cutOffPoint = 0;
  }
  while (log.size() && lowerBound < cutOffPoint) {
    log.erase(log.begin());
    if (log.size()) { lowerBound = log.begin()->first; }
  }
}

void Controller::statLeadIn(){
  statDropoff = Util::bootSecs() - 3;
}

void Controller::statOnActive(size_t id){
  if (statComm.getNow(id) >= statDropoff){
    // update the session with the latest data
    sessions[statComm.getSessId(id)].update(id, statComm);
  }
}

void Controller::statOnDisconnect(size_t id){
  // Check to see if cleanup is required (when a Session binary fails)
  const std::string thisSessionId = statComm.getSessId(id);
  sessions[thisSessionId].finish();
  // Try to lock to see if the session crashed during boot
  IPC::semaphore sessionLock;
  char semName[NAME_BUFFER_SIZE];
  snprintf(semName, NAME_BUFFER_SIZE, SEM_SESSION, thisSessionId.c_str());
  sessionLock.open(semName, O_CREAT | O_RDWR, ACCESSPERMS, 1);
  if (!sessionLock.tryWaitOneSecond()){
    // Session likely crashed during boot. Remove the session lock which was created on bootup of the session
    sessionLock.unlink();
  }else if (!statComm.sessIdExists(thisSessionId)){
    // There is no running process managing this session, so check if the data page still exists
    IPC::sharedPage dataPage;
    char userPageName[NAME_BUFFER_SIZE];
    snprintf(userPageName, NAME_BUFFER_SIZE, COMMS_SESSIONS, thisSessionId.c_str());
    dataPage.init(userPageName, 1, false, false);
    if(dataPage){
      // Session likely crashed while it was running
      dataPage.master = true;
      FAIL_MSG("Session '%s' got cancelled unexpectedly. Cleaning up the leftovers...", thisSessionId.c_str());
    }
    // Finally remove the session lock which was created on bootup of the session
    sessionLock.unlink();
  }
}

void Controller::statLeadOut(){}

/// Returns true if this stream has at least one connected client.
bool Controller::hasViewers(std::string streamName){
  if (sessions.size()){
    long long currTime = Util::bootSecs();
    for (std::map<std::string, statSession>::iterator it = sessions.begin(); it != sessions.end(); it++){
      if (it->second.getStreamName() == streamName &&
          (it->second.hasDataFor(currTime) || it->second.hasDataFor(currTime - 1))){
        return true;
      }
    }
  }
  return false;
}

/// Local-only helper function for fillTotals and fillClients
static bool hasEntry(const std::set<std::string> & dataSet, const std::string & entry, char splitter) {
  // Nothing selected? Always include.
  if (!dataSet.size()) { return true; }
  // Excluded literally? Always exclude
  if (dataSet.count("!" + entry)) { return false; }
  // Prefix excluded? Always exclude
  if (splitter) {
    size_t pos = entry.find(splitter);
    if (pos != std::string::npos) {
      if (dataSet.count("!" + entry.substr(0, pos))) { return false; }
    }
  }
  // Included literally? Always include
  if (dataSet.count(entry)) { return true; }
  // Prefix included? Always include
  if (splitter) {
    size_t pos = entry.find(splitter);
    if (pos != std::string::npos) {
      if (dataSet.count(entry.substr(0, pos))) { return true; }
    }
  }
  // Include if we only have exclusions, exclude in all other cases.
  bool onlyNegative = true;
  for (const std::string & E : dataSet) {
    if (E.size() && E[0] != '!') { onlyNegative = false; }
  }
  return onlyNegative;
}

/// This takes a "clients" request, and fills in the response data.
///
/// \api
/// `"clients"` requests take the form of:
/// ~~~~~~~~~~~~~~~{.js}
///{
///   //array of streamnames to accumulate. Empty means all.
///   "streams": ["streama", "streamb", "streamc"],
///   //array of protocols to accumulate. Empty means all.
///   "protocols": ["HLS", "HSS"],
///   //list of requested data fields. Empty means all.
///   "fields": ["host", "stream", "protocol", "conntime", "position", "down", "up", "downbps", "upbps","pktcount","pktlost","pktretransmit"],
///   //unix timestamp of measuring moment. Negative means X seconds ago. Empty means now.
///   "time": 1234567
///}
/// ~~~~~~~~~~~~~~~
/// OR
/// ~~~~~~~~~~~~~~~{.js}
/// [
///{},//request object as above
///{}//repeat the structure as many times as wanted
/// ]
/// ~~~~~~~~~~~~~~~
/// and are responded to as:
/// ~~~~~~~~~~~~~~~{.js}
///{
///   //unix timestamp of data. Always present, always absolute.
///   "time": 1234567,
///   //array of actually represented data fields.
///   "fields": [...]
///   //for all clients, the data in the order they appear in the "fields" field.
///   "data": [[x, y, z], [x, y, z], [x, y, z]]
///}
/// ~~~~~~~~~~~~~~~
/// In case of the second method, the response is an array in the same order as the requests.
void Controller::fillClients(JSON::Value &req, JSON::Value &rep){
  std::lock_guard<std::recursive_mutex> guard(statsMutex);
  // first, figure out the timestamp wanted
  int64_t reqTime = 0;
  uint64_t epoch = Util::epoch();
  uint64_t bSecs = Util::bootSecs();
  if (req.isMember("time")){reqTime = req["time"].asInt();}
  // to make sure no nasty timing business takes place, we store the case "now" as a bool.
  bool now = (reqTime == 0);
  //if in the last 600 seconds of unix time (or higher), assume unix time and subtract epoch from it
  if (reqTime > (int64_t)epoch - STAT_CUTOFF){reqTime -= Controller::systemBoot/1000;}
  // add the current time, if negative or zero.
  if (reqTime < 0){reqTime += bSecs;}
  if (reqTime == 0){
    // Ensure cutOffPoint is either time of boot or 10 minutes ago, whichever is closer.
    // Prevents wrapping around to high values close to system boot time.
    uint64_t cutOffPoint = bSecs;
    if (cutOffPoint > STAT_CUTOFF){
      cutOffPoint -= STAT_CUTOFF;
    }else{
      cutOffPoint = 0;
    }
    reqTime = cutOffPoint;
  }
  // at this point, we have the absolute timestamp in bootsecs.
  rep["time"] = reqTime + (Controller::systemBoot/1000); // fill the absolute timestamp

  uint32_t fields = 0;
  // next, figure out the fields wanted
  if (req.isMember("fields") && req["fields"].size()){
    jsonForEach(req["fields"], it){
      if ((*it).asStringRef() == "host"){fields |= STAT_CLI_HOST;}
      if ((*it).asStringRef() == "stream"){fields |= STAT_CLI_STREAM;}
      if ((*it).asStringRef() == "protocol"){fields |= STAT_CLI_PROTO;}
      if ((*it).asStringRef() == "conntime"){fields |= STAT_CLI_CONNTIME;}
      if ((*it).asStringRef() == "position"){fields |= STAT_CLI_POSITION;}
      if ((*it).asStringRef() == "down"){fields |= STAT_CLI_DOWN;}
      if ((*it).asStringRef() == "up"){fields |= STAT_CLI_UP;}
      if ((*it).asStringRef() == "downbps"){fields |= STAT_CLI_BPS_DOWN;}
      if ((*it).asStringRef() == "upbps"){fields |= STAT_CLI_BPS_UP;}
      if ((*it).asStringRef() == "sessid"){fields |= STAT_CLI_SESSID;}
      if ((*it).asStringRef() == "pktcount"){fields |= STAT_CLI_PKTCOUNT;}
      if ((*it).asStringRef() == "pktlost"){fields |= STAT_CLI_PKTLOST;}
      if ((*it).asStringRef() == "pktretransmit"){fields |= STAT_CLI_PKTRETRANSMIT;}
      if ((*it).asStringRef() == "tags") { fields |= STAT_CLI_TAGS; }
      if ((*it).asStringRef() == "pktrecover") { fields |= STAT_CLI_PKTRECOVER; }
      if ((*it).asStringRef() == "rtt") { fields |= STAT_CLI_RTT; }
      if ((*it).asStringRef() == "latency") { fields |= STAT_CLI_LATENCY; }
    }
  }
  // select all, if none selected
  if (!fields){fields = STAT_CLI_ALL;}

  // Allow selecting a specific session ID
  std::set<std::string> sessIds;
  if (req.isMember("sessids") && req["sessids"].size()) {
    jsonForEach (req["sessids"], it) { sessIds.insert((*it).asStringRef()); }
  }
  if (req.isMember("sessid") && req["sessid"].isString() && req["sessid"].size()) {
    sessIds.insert(req["sessid"].asStringRef());
  }
  // Filter by streamname
  std::set<std::string> streams;
  if (req.isMember("streams") && req["streams"].size()){
    jsonForEach(req["streams"], it){streams.insert((*it).asStringRef());}
  }
  if (req.isMember("stream") && req["stream"].isString() && req["stream"].size()) {
    streams.insert(req["stream"].asStringRef());
  }
  // Filter by protocol/connector
  std::set<std::string> protos;
  if (req.isMember("protocols") && req["protocols"].size()){
    jsonForEach(req["protocols"], it){protos.insert((*it).asStringRef());}
  }
  if (req.isMember("protocol") && req["protocol"].isString() && req["protocol"].size()) {
    protos.insert(req["protocol"].asStringRef());
  }
  // Filter by host
  std::set<std::string> hosts;
  if (req.isMember("hosts") && req["hosts"].size()) {
    jsonForEach (req["hosts"], it) { hosts.insert((*it).asStringRef()); }
  }
  if (req.isMember("host") && req["host"].isString() && req["host"].size()) { hosts.insert(req["host"].asStringRef()); }

  // output the selected fields
  rep["fields"].null();
  if (fields & STAT_CLI_HOST){rep["fields"].append("host");}
  if (fields & STAT_CLI_STREAM){rep["fields"].append("stream");}
  if (fields & STAT_CLI_PROTO){rep["fields"].append("protocol");}
  if (fields & STAT_CLI_CONNTIME){rep["fields"].append("conntime");}
  if (fields & STAT_CLI_POSITION){rep["fields"].append("position");}
  if (fields & STAT_CLI_DOWN){rep["fields"].append("down");}
  if (fields & STAT_CLI_UP){rep["fields"].append("up");}
  if (fields & STAT_CLI_BPS_DOWN){rep["fields"].append("downbps");}
  if (fields & STAT_CLI_BPS_UP){rep["fields"].append("upbps");}
  if (fields & STAT_CLI_SESSID){rep["fields"].append("sessid");}
  if (fields & STAT_CLI_PKTCOUNT){rep["fields"].append("pktcount");}
  if (fields & STAT_CLI_PKTLOST){rep["fields"].append("pktlost");}
  if (fields & STAT_CLI_PKTRETRANSMIT){rep["fields"].append("pktretransmit");}
  if (fields & STAT_CLI_PKTRECOVER) { rep["fields"].append("pktrecover"); }
  if (fields & STAT_CLI_RTT) { rep["fields"].append("rtt"); }
  if (fields & STAT_CLI_LATENCY) { rep["fields"].append("latency"); }
  if (fields & STAT_CLI_TAGS) { rep["fields"].append("tags"); }
  // output the data itself
  rep["data"].null();

  auto fillData = [&](statSession & S, uint64_t time) {
    const statLog & dta = S.curData.getDataFor(time);
    if (notEmpty(dta)) {
      JSON::Value & d = rep["data"].append();
      if (fields & STAT_CLI_HOST) { d.append(S.getStrHost(time)); }
      if (fields & STAT_CLI_STREAM) { d.append(S.getStreamName(time)); }
      if (fields & STAT_CLI_PROTO) { d.append(S.getConnectors(time)); }
      if (fields & STAT_CLI_CONNTIME) { d.append(S.getConnTime(time)); }
      if (fields & STAT_CLI_POSITION) { d.append(S.getLastSecond(time)); }
      if (fields & STAT_CLI_DOWN) { d.append(S.getDown(time)); }
      if (fields & STAT_CLI_UP) { d.append(S.getUp(time)); }
      if (fields & STAT_CLI_BPS_DOWN) { d.append(S.getBpsDown(time)); }
      if (fields & STAT_CLI_BPS_UP) { d.append(S.getBpsUp(time)); }
      if (fields & STAT_CLI_SESSID) { d.append(S.getSessId()); }
      if (fields & STAT_CLI_PKTCOUNT) { d.append(S.getPktCount(time)); }
      if (fields & STAT_CLI_PKTLOST) { d.append(S.getPktLost(time)); }
      if (fields & STAT_CLI_PKTRETRANSMIT) { d.append(S.getPktRetransmit(time)); }
      if (fields & STAT_CLI_PKTRECOVER) { d.append(S.getPktRecover(time)); }
      if (fields & STAT_CLI_RTT) { d.append(S.getRTT(time)); }
      if (fields & STAT_CLI_LATENCY) { d.append(S.getLatency(time)); }
      if (fields & STAT_CLI_TAGS) {
        JSON::Value & O = d.append();
        for (const std::string & T : S.tags) { O.append(T); }
      }
    }
  };

  if (sessIds.size()) {
    for (auto & it : sessIds) {
      if (sessions.count(it)) {
        statSession & S = sessions[it];
        unsigned long long time = reqTime;
        if (now && reqTime - S.getEnd() < 5) { time = S.getEnd(); }
        fillData(S, time);
      }
    }
  } else {
    // loop over all sessions
    if (sessions.size()) {
      for (auto & it : sessions) {
        unsigned long long time = reqTime;
        if (now && reqTime - it.second.getEnd() < 5) { time = it.second.getEnd(); }
        // data present and wanted? insert it!
        if (it.second.getEnd() < time || it.second.getStart() > time) { continue; }
        if (!hasEntry(streams, it.second.getStreamName(time), '+')) { continue; }
        if (!hasEntry(protos, it.second.getConnectors(time), ':')) { continue; }
        if (!hasEntry(hosts, it.second.getStrHost(time), 0)) { continue; }
        fillData(it.second, time);
      }
    }
  }
  // all done! return is by reference, so no need to return anything here.
}

/// This takes a "active_streams" request, and fills in the response data.
///
/// \api
/// `"active_streams"` and `"stats_streams"` requests may either be empty, in which case the
/// response looks like this:
/// ~~~~~~~~~~~~~~~{.js}
/// [
///   //Array of stream names
///   "streamA",
///   "streamB",
///   "streamC"
/// ]
/// ~~~~~~~~~~~~~~~
/// `"stats_streams"` will list all streams that any statistics data is available for, and only
/// those. `"active_streams"` only lists streams that are currently active, and only those. If the
/// request is an array, which may contain any of the following elements:
/// ~~~~~~~~~~~~~~~{.js}
/// [
///   //Array of requested data types
///   "clients", //Current viewer count
///   "lastms" //Current position in the live buffer, if live
/// ]
/// ~~~~~~~~~~~~~~~
/// In which case the response is changed into this format:
/// ~~~~~~~~~~~~~~~{.js}
///{
///   //Object of stream names, containing arrays in the same order as the request, with the same
///   data "streamA":[
///     0,
///     60000
///   ]
///   "streamB":[
///      //....
///   ]
///   //...
///}
/// ~~~~~~~~~~~~~~~
/// All streams that any statistics data is available for are listed, and only those streams.
void Controller::fillHasStats(JSON::Value &req, JSON::Value &rep){
  // collect the data first
  std::set<std::string> streams;
  std::map<std::string, uint64_t> clients;
  // check all sessions
  {
    std::lock_guard<std::recursive_mutex> guard(statsMutex);
    if (sessions.size()){
      for (std::map<std::string, statSession>::iterator it = sessions.begin(); it != sessions.end(); it++){
        if (it->second.getSessType() == SESS_INPUT){
          streams.insert(it->second.getStreamName());
        }else{
          streams.insert(it->second.getStreamName());
          if (it->second.getSessType() == SESS_VIEWER){clients[it->second.getStreamName()]++;}
        }
      }
    }
  }
  // Good, now output what we found...
  rep.null();
  for (std::set<std::string>::iterator it = streams.begin(); it != streams.end(); it++){
    if (req.isArray()){
      rep[*it].null();
      jsonForEach(req, j){
        if (j->asStringRef() == "clients"){rep[*it].append(clients[*it]);}
        if (j->asStringRef() == "lastms"){
          DTSC::Meta M(*it, false, false);
          if (M){
            uint64_t lms = 0;
            std::set<size_t> validTracks = M.getValidTracks();
            for (std::set<size_t>::iterator jt = validTracks.begin(); jt != validTracks.end(); jt++){
              if (M.getLastms(*jt) > lms){lms = M.getLastms(*jt);}
            }
            rep[*it].append(lms);
          }else{
            rep[*it].append(-1);
          }
        }
      }
    }else{
      rep.append(*it);
    }
  }
  // all done! return is by reference, so no need to return anything here.
}

void Controller::fillActive(JSON::Value &req, JSON::Value &rep){
  //check what values we wanted to receive
  JSON::Value fields;
  JSON::Value streams;
  bool objMode = false;
  bool longForm = false;
  if (req.isArray()){
    fields = req;
  }else if (req.isObject()){
    objMode = true;
    if (req.isMember("fields") && req["fields"].isArray()){
      fields = req["fields"];
    }
    if (req.isMember("streams") && req["streams"].isArray()){
      streams = req["streams"];
    }
    if (req.isMember("streams") && req["streams"].isString()){
      streams.append(req["streams"]);
    }
    if (req.isMember("stream") && req["stream"].isString()){
      streams.append(req["stream"]);
    }
    if (req.isMember("longform") && req["longform"].asBool()){
      longForm = true;
    }
    if (!fields.size()){
      fields.append("status");
      fields.append("viewers");
      fields.append("inputs");
      fields.append("outputs");
      fields.append("tracks");
      fields.append("views");
      fields.append("viewseconds");
      fields.append("upbytes");
      fields.append("upbytes_in");
      fields.append("upbytes_out");
      fields.append("downbytes");
      fields.append("downbytes_in");
      fields.append("downbytes_out");
      fields.append("packsent");
      fields.append("packloss");
      fields.append("packretrans");
      fields.append("packrecover");
      fields.append("packsent_in");
      fields.append("packloss_in");
      fields.append("packretrans_in");
      fields.append("packrecover_in");
      fields.append("packsent_out");
      fields.append("packloss_out");
      fields.append("packretrans_out");
      fields.append("packrecover_out");
      fields.append("firstms");
      fields.append("lastms");
      //fields.append("zerounix");
      fields.append("health");
      fields.append("pid");
      fields.append("tags");
      fields.append("rtt");
      fields.append("rtt_in");
      fields.append("rtt_out");
      fields.append("latency_in");
      fields.append("latency_out");
    }
  }
  // collect the data first
  rep.null();
  if (objMode && !longForm){
    rep["fields"] = fields;
  }
  DTSC::Meta M;
  {
    std::lock_guard<std::recursive_mutex> guard(statsMutex);
    for (std::map<std::string, struct streamTotals>::iterator it = streamStats.begin(); it != streamStats.end(); ++it){
      //If specific streams were requested, match and skip non-matching
      if (streams.size()){
        bool match = false;
        jsonForEachConst(streams, s){
          if (!s->isString()){continue;}
          if (s->asStringRef() == it->first || (*(s->asStringRef().rbegin()) == '+' && it->first.substr(0, s->asStringRef().size()) == s->asStringRef())){
            match = true;
            break;
          }
        }
        if (!match){continue;}
      }
      if (!fields.size()){
        rep.append(it->first);
        continue;
      }
      JSON::Value & S = (objMode && !longForm) ? (rep["data"][it->first]) : (rep[it->first]);
      S.null();
      jsonForEachConst(fields, j){
        JSON::Value & F = longForm ? (S[j->asStringRef()]) : (S.append());
        if (j->asStringRef() == "clients"){
          F = it->second.currViews+it->second.currIns+it->second.currOuts;
        }else if (j->asStringRef() == "viewers"){
          F = it->second.currViews;
        }else if (j->asStringRef() == "inputs"){
          F = it->second.currIns;
        }else if (j->asStringRef() == "outputs"){
          F = it->second.currOuts;
        } else if (j->asStringRef() == "tags") {
          for (const std::string & t : it->second.tags) { F.append(t); }
        } else if (j->asStringRef() == "unspecified") {
          F = it->second.currUnspecified;
        } else if (j->asStringRef() == "views") {
          F = it->second.viewers;
        } else if (j->asStringRef() == "viewseconds") {
          F = it->second.viewSeconds;
        } else if (j->asStringRef() == "upbytes") {
          F = it->second.upBytes;
        } else if (j->asStringRef() == "downbytes") {
          F = it->second.downBytes;
        } else if (j->asStringRef() == "upbytes_in") {
          F = it->second.upBytes_in;
        } else if (j->asStringRef() == "downbytes_in") {
          F = it->second.downBytes_in;
        } else if (j->asStringRef() == "upbytes_out") {
          F = it->second.upBytes_out;
        } else if (j->asStringRef() == "downbytes_out") {
          F = it->second.downBytes_out;
        } else if (j->asStringRef() == "packsent") {
          F = it->second.packSent;
        } else if (j->asStringRef() == "packloss") {
          F = it->second.packLoss;
        } else if (j->asStringRef() == "packretrans") {
          F = it->second.packRetrans;
        } else if (j->asStringRef() == "packrecover") {
          F = it->second.packRecover;
        } else if (j->asStringRef() == "packsent_in") {
          F = it->second.packSent_in;
        } else if (j->asStringRef() == "packloss_in") {
          F = it->second.packLoss_in;
        } else if (j->asStringRef() == "packretrans_in") {
          F = it->second.packRetrans_in;
        } else if (j->asStringRef() == "packrecover_in") {
          F = it->second.packRecover_in;
        } else if (j->asStringRef() == "packsent_out") {
          F = it->second.packSent_out;
        } else if (j->asStringRef() == "packloss_out") {
          F = it->second.packLoss_out;
        } else if (j->asStringRef() == "packretrans_out") {
          F = it->second.packRetrans_out;
        } else if (j->asStringRef() == "packrecover_out") {
          F = it->second.packRecover_out;
        } else if (j->asStringRef() == "rtt" && it->second.rtt_count) {
          F = it->second.rtt / it->second.rtt_count;
        } else if (j->asStringRef() == "rtt_in" && it->second.rtt_in_count) {
          F = it->second.rtt_in / it->second.rtt_in_count;
        } else if (j->asStringRef() == "rtt_out" && it->second.rtt_out_count) {
          F = it->second.rtt_out / it->second.rtt_out_count;
        } else if (j->asStringRef() == "latency_in" && it->second.latency_in_count) {
          F = it->second.latency_in / it->second.latency_in_count;
        } else if (j->asStringRef() == "latency_out" && it->second.latency_out_count) {
          F = it->second.latency_out / it->second.latency_out_count;
        } else if (j->asStringRef() == "firstms") {
          if (!M || M.getStreamName() != it->first){M.reInit(it->first, false, false);}
          if (M){
            uint64_t fms = 0;
            std::set<size_t> validTracks = M.getValidTracks();
            for (std::set<size_t>::iterator jt = validTracks.begin(); jt != validTracks.end(); jt++){
              if (M.getFirstms(*jt) < fms){fms = M.getFirstms(*jt);}
            }
            F = fms;
          }
        } else if (j->asStringRef() == "lastms") {
          if (!M || M.getStreamName() != it->first){M.reInit(it->first, false, false);}
          if (M){
            uint64_t lms = 0;
            std::set<size_t> validTracks = M.getValidTracks();
            for (std::set<size_t>::iterator jt = validTracks.begin(); jt != validTracks.end(); jt++){
              if (M.getLastms(*jt) > lms){lms = M.getLastms(*jt);}
            }
            F = lms;
          }
        } else if (j->asStringRef() == "zerounix") {
          if (!M || M.getStreamName() != it->first){M.reInit(it->first, false, false);}
          if (M && M.getLive()){
            F = (M.getBootMsOffset() + (Util::unixMS() - Util::bootMS())) / 1000;
          }
        } else if (j->asStringRef() == "health") {
          if (!M || M.getStreamName() != it->first){M.reInit(it->first, false, false);}
          if (M){M.getHealthJSON(F);}
        } else if (j->asStringRef() == "tracks") {
          if (!M || M.getStreamName() != it->first){M.reInit(it->first, false, false);}
          if (M){
            F = (uint64_t)M.getValidTracks().size();
          }
        } else if (j->asStringRef() == "sourcepids") {
          if (!M || M.getStreamName() != it->first){M.reInit(it->first, false, false);}
          if (M){
            std::set<uint64_t> pids;
            std::set<size_t> trks = M.getValidTracks();
            for (std::set<size_t>::iterator ti = trks.begin(); ti != trks.end(); ++ti){
              pids.insert(M.isClaimedBy(*ti));
            }
            pids.erase(0);
            F.shrink(0);
            for (std::set<uint64_t>::iterator pi = pids.begin(); pi != pids.end(); ++pi){
              F.append(*pi);
            }
          }
        } else if (j->asStringRef() == "status") {
          uint8_t ss = Util::getStreamStatus(it->first);
          switch (ss){
            case STRMSTAT_OFF: F = "Offline"; break;
            case STRMSTAT_INIT: F = "Initializing"; break;
            case STRMSTAT_BOOT: F = "Input booting"; break;
            case STRMSTAT_WAIT: F = "Waiting for data"; break;
            case STRMSTAT_READY: F = "Online"; break;
            case STRMSTAT_SHUTDOWN: F = "Shutting down"; break;
            default: F = "Invalid / Unknown"; break;
          }
        } else if (j->asStringRef() == "pid") {
          F.shrink(0);
          {
            char pageName[NAME_BUFFER_SIZE];
            snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_IPID, it->first.c_str());
            IPC::sharedPage pidPage(pageName, 8, false, false);
            if (pidPage){F.prepend(*(uint64_t*)(pidPage.mapped));}
          }
          {
            char pageName[NAME_BUFFER_SIZE];
            snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_PPID, it->first.c_str());
            IPC::sharedPage pidPage(pageName, 8, false, false);
            if (pidPage){F.prepend(*(uint64_t*)(pidPage.mapped));}
          }
        }
      }
    }
  }
  // all done! return is by reference, so no need to return anything here.
}

class totalsData{
public:
  totalsData(){
    clients = 0;
    inputs = 0;
    outputs = 0;
    unspecified = 0;
    downbps = 0;
    upbps = 0;
    pktCount = 0;
    pktLost = 0;
    pktRetransmit = 0;
    pktRecover = 0;
  }
  void add(uint64_t down, uint64_t up, Controller::sessType sT, uint64_t pCount, uint64_t pLost, uint64_t pRetransmit,
           uint64_t pRecover) {
    switch (sT){
    case Controller::SESS_VIEWER: clients++; break;
    case Controller::SESS_INPUT: inputs++; break;
    case Controller::SESS_OUTPUT: outputs++; break;
    case Controller::SESS_UNSPECIFIED: unspecified++; break;
    default: break;
    }
    downbps += down;
    upbps += up;
    pktCount += pCount;
    pktLost += pLost;
    pktRetransmit += pRetransmit;
    pktRecover += pRecover;
  }
  uint64_t clients;
  uint64_t inputs;
  uint64_t outputs;
  uint64_t unspecified;
  uint64_t downbps;
  uint64_t upbps;
  uint64_t pktCount;
  uint64_t pktLost;
  uint64_t pktRetransmit;
  uint64_t pktRecover;
};

/// This takes a "totals" request, and fills in the response data.
void Controller::fillTotals(JSON::Value &req, JSON::Value &rep){
  std::lock_guard<std::recursive_mutex> guard(statsMutex);
  // first, figure out the timestamps wanted
  int64_t reqStart = 0;
  int64_t reqEnd = 0;
  uint64_t epoch = Util::epoch();
  uint64_t bSecs = Util::bootSecs();
  if (req.isMember("start")){reqStart = req["start"].asInt();}
  if (req.isMember("end")){reqEnd = req["end"].asInt();}
  //if the reqStart or reqEnd is greater than current bootsecs, assume unix time and subtract epoch from it
  if (reqStart > (int64_t)epoch - STAT_CUTOFF){reqStart -= Controller::systemBoot/1000;}
  if (reqEnd > (int64_t)epoch - STAT_CUTOFF){reqEnd -= Controller::systemBoot/1000;}
  // add the current time, if negative or zero.
  if (reqStart < 0){reqStart += bSecs;}
  if (reqStart == 0){
    // Ensure cutOffPoint is either time of boot or 10 minutes ago, whichever is closer.
    // Prevents wrapping around to high values close to system boot time.
    uint64_t cutOffPoint = bSecs;
    if (cutOffPoint > STAT_CUTOFF){
      cutOffPoint -= STAT_CUTOFF;
    }else{
      cutOffPoint = 0;
    }
    reqStart = cutOffPoint;
  }
  if (reqEnd <= 0){reqEnd += bSecs;}
  // at this point, reqStart and reqEnd are the absolute timestamp in bootsecs.
  if (reqEnd < reqStart){reqEnd = reqStart;}
  if (reqEnd > bSecs){reqEnd = bSecs;}

  unsigned int fields = 0;
  // next, figure out the fields wanted
  if (req.isMember("fields") && req["fields"].size()){
    jsonForEach(req["fields"], it){
      if ((*it).asStringRef() == "clients"){fields |= STAT_TOT_CLIENTS;}
      if ((*it).asStringRef() == "inputs"){fields |= STAT_TOT_INPUTS;}
      if ((*it).asStringRef() == "outputs"){fields |= STAT_TOT_OUTPUTS;}
      if ((*it).asStringRef() == "downbps"){fields |= STAT_TOT_BPS_DOWN;}
      if ((*it).asStringRef() == "upbps"){fields |= STAT_TOT_BPS_UP;}
      if ((*it).asStringRef() == "perc_lost"){fields |= STAT_TOT_PERCLOST;}
      if ((*it).asStringRef() == "perc_retrans"){fields |= STAT_TOT_PERCRETRANS;}
      if ((*it).asStringRef() == "perc_recover") { fields |= STAT_TOT_PERCRECOVER; }
    }
  }
  // select all, if none selected
  if (!fields){fields = STAT_TOT_ALL;}

  // Filter by streamname
  std::set<std::string> streams;
  if (req.isMember("streams") && req["streams"].size()){
    jsonForEach(req["streams"], it){streams.insert((*it).asStringRef());}
  }
  if (req.isMember("stream") && req["stream"].isString() && req["stream"].size()) {
    streams.insert(req["stream"].asStringRef());
  }
  // Filter by protocol/connector
  std::set<std::string> protos;
  if (req.isMember("protocols") && req["protocols"].size()){
    jsonForEach(req["protocols"], it){protos.insert((*it).asStringRef());}
  }
  if (req.isMember("protocol") && req["protocol"].isString() && req["protocol"].size()) {
    protos.insert(req["protocol"].asStringRef());
  }
  // Filter by host
  std::set<std::string> hosts;
  if (req.isMember("hosts") && req["hosts"].size()) {
    jsonForEach (req["hosts"], it) { hosts.insert((*it).asStringRef()); }
  }
  if (req.isMember("host") && req["host"].isString() && req["host"].size()) { hosts.insert(req["host"].asStringRef()); }

  // output the selected fields
  rep["fields"].null();
  if (fields & STAT_TOT_CLIENTS){rep["fields"].append("clients");}
  if (fields & STAT_TOT_INPUTS){rep["fields"].append("inputs");}
  if (fields & STAT_TOT_OUTPUTS){rep["fields"].append("outputs");}
  if (fields & STAT_TOT_BPS_DOWN){rep["fields"].append("downbps");}
  if (fields & STAT_TOT_BPS_UP){rep["fields"].append("upbps");}
  if (fields & STAT_TOT_PERCLOST){rep["fields"].append("perc_lost");}
  if (fields & STAT_TOT_PERCRETRANS){rep["fields"].append("perc_retrans");}
  if (fields & STAT_TOT_PERCRECOVER) { rep["fields"].append("perc_recover"); }
  // start data collection
  std::map<uint64_t, totalsData> totalsCount;
  // loop over all sessions
  /// \todo Make the interval configurable instead of 1 second
  if (sessions.size()){
    for (auto & it : sessions) {
      // data present and wanted? insert it!
      if (it.second.getEnd() < reqStart || it.second.getStart() > reqEnd) { continue; }
      if (!hasEntry(streams, it.second.getStreamName(), '+')) { continue; }
      if (!hasEntry(protos, it.second.getConnectors(), ':')) { continue; }
      if (!hasEntry(hosts, it.second.getStrHost(), 0)) { continue; }
      for (unsigned long long i = reqStart; i <= reqEnd; ++i) {
        if (it.second.hasDataFor(i)) {
          totalsCount[i].add(it.second.getBpsDown(i), it.second.getBpsUp(i), it.second.getSessType(), it.second.getPktCount(),
                             it.second.getPktLost(), it.second.getPktRetransmit(), it.second.getPktRecover());
        }
      }
    }
  }
  // output the data itself
  if (!totalsCount.size()){
    // Oh noes! No data. We'll just reply with a bunch of nulls.
    rep["start"].null();
    rep["end"].null();
    rep["data"].null();
    rep["interval"].null();
    return;
  }
  // yay! We have data!
  rep["start"] = totalsCount.begin()->first + (Controller::systemBoot/1000);
  rep["end"] = totalsCount.rbegin()->first + (Controller::systemBoot/1000);
  rep["data"].null();
  rep["interval"].null();
  uint64_t prevT = 0;
  JSON::Value i;
  for (std::map<uint64_t, totalsData>::iterator it = totalsCount.begin(); it != totalsCount.end(); it++){
    JSON::Value d;
    if (fields & STAT_TOT_CLIENTS){d.append(it->second.clients);}
    if (fields & STAT_TOT_INPUTS){d.append(it->second.inputs);}
    if (fields & STAT_TOT_OUTPUTS){d.append(it->second.outputs);}
    if (fields & STAT_TOT_BPS_DOWN){d.append(it->second.downbps);}
    if (fields & STAT_TOT_BPS_UP){d.append(it->second.upbps);}
    if (fields & STAT_TOT_PERCLOST){
      if (it->second.pktCount > 0){
        d.append((double)(it->second.pktLost * 100) / it->second.pktCount);
      }else{
        d.append(0);
      }
    }
    if (fields & STAT_TOT_PERCRETRANS){
      if (it->second.pktCount > 0){
        d.append((double)(it->second.pktRetransmit * 100) / it->second.pktCount);
      }else{
        d.append(0);
      }
    }
    if (fields & STAT_TOT_PERCRECOVER) {
      if (it->second.pktLost > 0) {
        d.append((double)(it->second.pktRecover * 100) / it->second.pktLost);
      } else {
        d.append(0);
      }
    }
    rep["data"].append(d);
    if (prevT){
      if (i.size() < 2){
        i.append(1u);
        i.append(it->first - prevT);
      }else{
        if (i[1u].asInt() != it->first - prevT){
          rep["interval"].append(i);
          i[0u] = 1u;
          i[1u] = it->first - prevT;
        }else{
          i[0u] = i[0u].asInt() + 1;
        }
      }
    }
    prevT = it->first;
  }
  if (i.size() > 1){
    rep["interval"].append(i);
    i.null();
  }
  // all done! return is by reference, so no need to return anything here.
}

void Controller::handlePrometheus(HTTP::Parser &H, Socket::Connection &conn, int mode){
  std::string jsonp;
  switch (mode){
  case PROMETHEUS_TEXT: H.SetHeader("Content-Type", "text/plain; version=0.0.4"); break;
  case PROMETHEUS_JSON:
    H.SetHeader("Content-Type", "text/json");
    H.setCORSHeaders();
    if (H.GetVar("callback") != ""){jsonp = H.GetVar("callback");}
    if (H.GetVar("jsonp") != ""){jsonp = H.GetVar("jsonp");}
    break;
  }
  H.SetHeader("Server", APPIDENT);
  H.StartResponse("200", "OK", H, conn, true);

  // Counters of current active viewers, inputs and outputs of the Session stats cache
  std::map<std::string, uint32_t> outputs;
  uint32_t totViewers = 0;
  uint32_t totInputs = 0;
  uint32_t totOutputs = 0;
  uint32_t totUnspecified = 0;
  for (uint64_t idx = 0; idx < statComm.recordCount(); idx++){
    if (statComm.getStatus(idx) == COMM_STATUS_INVALID || statComm.getStatus(idx) & COMM_STATUS_DISCONNECT){continue;}
    const std::string thisSessId = statComm.getSessId(idx);
    // Count active viewers, inputs, outputs and protocols
    if (thisSessId[0] == 'I'){
      totInputs++;
    }else if (thisSessId[0] == 'U'){
      totUnspecified++;
    }else if (thisSessId[0] == 'O'){
      totOutputs++;
    }else{
      totViewers++;
      outputs[statComm.getConnector(idx)]++;
    }
  }

  // Collect core server stats
  uint64_t bw_up_total = 0, bw_down_total = 0;
  {
    std::ifstream netUsage("/proc/net/dev");
    while (netUsage){
      char line[300];
      netUsage.getline(line, 300);
      long long unsigned sent = 0;
      long long unsigned recv = 0;
      char iface[10];
      if (sscanf(line, "%9s %llu %*u %*u %*u %*u %*u %*u %*u %llu", iface, &recv, &sent) == 3){
        if (iface[0] != 'l' || iface[1] != 'o'){
          bw_down_total += recv;
          bw_up_total += sent;
        }
      }
    }
  }

  if (mode == PROMETHEUS_TEXT){
    std::stringstream response;
    response << "# HELP mist_logs Count of log messages since server start.\n";
    response << "# TYPE mist_logs counter\n";
    response << "mist_logs " << Controller::logCounter << "\n\n";
    response << "# HELP mist_cpu Total CPU usage in tenths of percent.\n";
    response << "# TYPE mist_cpu gauge\n";
    response << "mist_cpu " << getCpuUse() << "\n\n";
    response << "# HELP mist_mem_total Total memory available in KiB.\n";
    response << "# TYPE mist_mem_total gauge\n";
    response << "mist_mem_total " << getMemTotal() * 1024 << "\n\n";
    response << "# HELP mist_mem_used Total memory in use in KiB.\n";
    response << "# TYPE mist_mem_used gauge\n";
    response << "mist_mem_used " << getMemUsed() * 1024 << "\n\n";

#if !defined(__CYGWIN__) && !defined(_WIN32) && !defined(__APPLE__)
    response << "# HELP mist_shm_total Total shared memory available in KiB.\n";
    response << "# TYPE mist_shm_total gauge\n";
    response << "mist_shm_total " << getShmTotal() * 1024 << "\n\n";
    response << "# HELP mist_shm_used Total shared memory in use in KiB.\n";
    response << "# TYPE mist_shm_used gauge\n";
    response << "mist_shm_used " << getShmUsed() * 1024 << "\n\n";
#endif

    response << "# HELP mist_viewseconds_total Number of seconds any media was received by a viewer.\n";
    response << "# TYPE mist_viewseconds_total counter\n";
    response << "mist_viewseconds_total " << servSeconds + viewSecondsTotal << "\n";

    response << "\n# HELP mist_sessions_count Counts of unique sessions by type since server "
                "start.\n";
    response << "# TYPE mist_sessions_count counter\n";
    response << "mist_sessions_count{sessType=\"viewers\"}" << servViewers << "\n";
    response << "mist_sessions_count{sessType=\"incoming\"}" << servInputs << "\n";
    response << "mist_sessions_count{sessType=\"unspecified\"}" << servUnspecified << "\n";
    response << "mist_sessions_count{sessType=\"outgoing\"}" << servOutputs << "\n\n";

    response << "# HELP mist_bw_total Count of bytes handled since server start, by direction.\n";
    response << "# TYPE mist_bw_total counter\n";
    response << "stat_bw_total{direction=\"up\"}" << bw_up_total << "\n";
    response << "stat_bw_total{direction=\"down\"}" << bw_down_total << "\n\n";
    response << "mist_bw_total{direction=\"up\"}" << servUpBytes << "\n";
    response << "mist_bw_total{direction=\"down\"}" << servDownBytes << "\n\n";
    response << "mist_bw_other{direction=\"up\"}" << servUpOtherBytes << "\n";
    response << "mist_bw_other{direction=\"down\"}" << servDownOtherBytes << "\n\n";
    response << "mist_bw_limit " << bwLimit << "\n\n";

    response << "# HELP mist_packets_total Total number of packets sent/received/lost over lossy protocols, server-wide.\n";
    response << "# TYPE mist_packets_total counter\n";
    response << "mist_packets_total{pkttype=\"sent\"}" << servPackSent << "\n";
    response << "mist_packets_total{pkttype=\"lost\"}" << servPackLoss << "\n";
    response << "mist_packets_total{pkttype=\"retrans\"}" << servPackRetrans << "\n";
    response << "mist_packets_total{pkttype=\"recover\"}" << servPackRecover << "\n";

    if (outputs.size()){
      response << "# HELP mist_outputs Number of viewers active right now, server-wide, by output type.\n";
      response << "# TYPE mist_outputs gauge\n";
      for (std::map<std::string, uint32_t>::iterator it = outputs.begin(); it != outputs.end(); ++it){
        response << "mist_outputs{output=\"" << it->first << "\"}" << it->second << "\n";
      }
      response << "\n";
    }

    {// Scope for shortest possible blocking of statsMutex
      std::lock_guard<std::recursive_mutex> guard(statsMutex);
      if (!Controller::conf.is_active){return;}

      response << "# HELP mist_sessions_total Number of sessions active right now, server-wide, by type.\n";
      response << "# TYPE mist_sessions_total gauge\n";
      response << "mist_sessions_total{sessType=\"viewers\"}" << totViewers << "\n";
      response << "mist_sessions_total{sessType=\"incoming\"}" << totInputs << "\n";
      response << "mist_sessions_total{sessType=\"outgoing\"}" << totOutputs << "\n";
      response << "mist_sessions_total{sessType=\"unspecified\"}" << totUnspecified << "\n";
      response << "mist_sessions_total{sessType=\"cached\"}" << sessions.size() << "\n";

      response << "\n# HELP mist_viewcount Count of unique viewer sessions since stream start, per "
                  "stream.\n";
      response << "# TYPE mist_viewcount counter\n";
      response << "# HELP mist_viewseconds Number of seconds any media was received by a viewer.\n";
      response << "# TYPE mist_viewseconds counter\n";
      response << "# HELP mist_bw Count of bytes handled since stream start, by direction.\n";
      response << "# TYPE mist_bw counter\n";
      response << "# HELP mist_packets Total number of packets sent/received/lost over lossy protocols.\n";
      response << "# TYPE mist_packets counter\n";
      for (std::map<std::string, struct streamTotals>::iterator it = streamStats.begin();
            it != streamStats.end(); ++it){
        response << "mist_sessions{stream=\"" << it->first << "\",sessType=\"viewers\"}"
                  << it->second.currViews << "\n";
        response << "mist_sessions{stream=\"" << it->first << "\",sessType=\"incoming\"}"
                  << it->second.currIns << "\n";
        response << "mist_sessions{stream=\"" << it->first << "\",sessType=\"outgoing\"}"
                  << it->second.currOuts << "\n";
        response << "mist_sessions{stream=\"" << it->first << "\",sessType=\"unspecified\"}"
                  << it->second.currUnspecified << "\n";
        response << "mist_viewcount{stream=\"" << it->first << "\"}" << it->second.viewers << "\n";
        response << "mist_viewseconds{stream=\"" << it->first << "\"} " << it->second.viewSeconds << "\n";
        response << "mist_bw{stream=\"" << it->first << "\",direction=\"up\"}" << it->second.upBytes << "\n";
        response << "mist_bw{stream=\"" << it->first << "\",direction=\"down\"}" << it->second.downBytes << "\n";
        response << "mist_bw_dir{stream=\"" << it->first << "\",direction=\"in,up\"}" << it->second.upBytes_in << "\n";
        response << "mist_bw_dir{stream=\"" << it->first << "\",direction=\"in,down\"}" << it->second.downBytes_in << "\n";
        response << "mist_bw_dir{stream=\"" << it->first << "\",direction=\"out,up\"}" << it->second.upBytes_out << "\n";
        response << "mist_bw_dir{stream=\"" << it->first << "\",direction=\"out,down\"}" << it->second.downBytes_out << "\n";
        response << "mist_packets{stream=\"" << it->first << "\",pkttype=\"sent\"}" << it->second.packSent << "\n";
        response << "mist_packets{stream=\"" << it->first << "\",pkttype=\"lost\"}" << it->second.packLoss << "\n";
        response << "mist_packets{stream=\"" << it->first << "\",pkttype=\"retrans\"}" << it->second.packRetrans << "\n";
        response << "mist_packets{stream=\"" << it->first << "\",pkttype=\"recover\"}" << it->second.packRecover << "\n";

        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"sent\",direction=\"in\"}"
                 << it->second.packSent_in << "\n";
        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"lost\",direction=\"in\"}"
                 << it->second.packLoss_in << "\n";
        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"retrans\",direction=\"in\"}"
                 << it->second.packRetrans_in << "\n";
        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"recover\",direction=\"in\"}"
                 << it->second.packRecover_in << "\n";

        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"sent\",direction=\"out\"}"
                 << it->second.packSent_out << "\n";
        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"lost\",direction=\"out\"}"
                 << it->second.packLoss_out << "\n";
        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"retrans\",direction=\"out\"}"
                 << it->second.packRetrans_out << "\n";
        response << "mist_packets_dir{stream=\"" << it->first << "\",pkttype=\"recover\",direction=\"out\"}"
                 << it->second.packRecover_out << "\n";

        if (it->second.rtt_in_count) {
          response << "mist_rtt{stream=\"" << it->first << "\",direction=\"in\"}"
                   << it->second.rtt_in / it->second.rtt_in_count << "\n";
        }
        if (it->second.rtt_out_count) {
          response << "mist_rtt{stream=\"" << it->first << "\",direction=\"out\"}"
                   << it->second.rtt_out / it->second.rtt_out_count << "\n";
        }
        if (it->second.latency_in_count) {
          response << "mist_latency{stream=\"" << it->first << "\",direction=\"in\"}"
                   << it->second.latency_in / it->second.latency_in_count << "\n";
        }
        if (it->second.latency_out_count) {
          response << "mist_latency{stream=\"" << it->first << "\",direction=\"out\"}"
                   << it->second.latency_out / it->second.latency_out_count << "\n";
        }
      }

      if (Controller::triggerStats.size()){
        response << "\n# HELP mist_trigger_count Total executions for the given trigger\n";
        response << "# HELP mist_trigger_time Total execution time in millis for the given trigger\n";
        response << "# HELP mist_trigger_fails Total failed executions for the given trigger\n";
        for (std::map<std::string, Controller::triggerLog>::iterator it = Controller::triggerStats.begin();
            it != Controller::triggerStats.end(); it++){
          response << "mist_trigger_count{trigger=\"" << it->first << "\"}" << it->second.totalCount << "\n";
          response << "mist_trigger_time{trigger=\"" << it->first << "\"}" << it->second.ms << "\n";
          response << "mist_trigger_fails{trigger=\"" << it->first << "\"}" << it->second.failCount << "\n";
        }
        response << "\n";
      }
    }
    H.Chunkify(response.str(), conn);
  }
  if (mode == PROMETHEUS_JSON){
    JSON::Value resp;
    resp["cpu"] = getCpuUse();
    resp["mem_total"] = getMemTotal() * 1024;
    resp["mem_used"] = getMemUsed() * 1024;
#if !defined(__CYGWIN__) && !defined(_WIN32) && !defined(__APPLE__)
    resp["shm_total"] = getShmTotal() * 1024;
    resp["shm_used"] = getShmUsed() * 1024;
#endif
    resp["logs"] = Controller::logCounter;
    resp["curr"].append(totViewers);
    resp["curr"].append(totInputs);
    resp["curr"].append(totOutputs);
    resp["curr"].append(totUnspecified);
    resp["tot"].append(servViewers);
    resp["tot"].append(servInputs);
    resp["tot"].append(servOutputs);
    resp["tot"].append(servUnspecified);
    resp["st"].append(bw_up_total);
    resp["st"].append(bw_down_total);
    resp["bw"].append(servUpBytes);
    resp["bw"].append(servDownBytes);
    resp["pkts"].append(servPackSent);
    resp["pkts"].append(servPackLoss);
    resp["pkts"].append(servPackRetrans);
    resp["pkts"].append(servPackRecover);
    resp["bwlimit"] = bwLimit;
    {// Scope for shortest possible blocking of statsMutex
      std::lock_guard<std::recursive_mutex> guard(statsMutex);
      if (!Controller::conf.is_active){return;}
      resp["curr"].append((uint64_t)sessions.size());

      if (Controller::triggerStats.size()){
        for (std::map<std::string, Controller::triggerLog>::iterator it = Controller::triggerStats.begin();
            it != Controller::triggerStats.end(); it++){
          JSON::Value &tVal = resp["triggers"][it->first];
          tVal["count"] = it->second.totalCount;
          tVal["ms"] = it->second.ms;
          tVal["fails"] = it->second.failCount;
        }
      }
      if (Storage["config"].isMember("location") && Storage["config"]["location"].isMember("lat") && Storage["config"]["location"].isMember("lon")){
        resp["loc"]["lat"] = Storage["config"]["location"]["lat"].asDouble();
        resp["loc"]["lon"] = Storage["config"]["location"]["lon"].asDouble();
        if (Storage["config"]["location"].isMember("name")){
          resp["loc"]["name"] = Storage["config"]["location"]["name"].asStringRef();
        }
      }
      resp["obw"].append(servUpOtherBytes);
      resp["obw"].append(servDownOtherBytes);

      for (std::map<std::string, struct streamTotals>::iterator it = streamStats.begin();
           it != streamStats.end(); ++it){
        JSON::Value & strm = resp["streams"][it->first];
        uint8_t strmStat = Util::getStreamStatus(it->first);
        strm["tot"].append(it->second.viewers);
        strm["tot"].append(strmStat == STRMSTAT_READY ? it->second.inputs : 0);
        strm["tot"].append(it->second.outputs);
        strm["bw"].append(it->second.upBytes);
        strm["bw"].append(it->second.downBytes);
        strm["curr"].append(it->second.currViews);
        strm["curr"].append(it->second.currIns);
        strm["curr"].append(it->second.currOuts);
        strm["curr"].append(it->second.currUnspecified);
        strm["pkts"].append(it->second.packSent);
        strm["pkts"].append(it->second.packLoss);
        strm["pkts"].append(it->second.packRetrans);
        strm["pkts"].append(it->second.packRecover);
        if (it->second.tags.count("replicated")) { strm["rep"] = true; }
      }
      for (std::map<std::string, uint32_t>::iterator it = outputs.begin(); it != outputs.end(); ++it){
        resp["output_counts"][it->first] = it->second;
      }
    }

    jsonForEach(Storage["streams"], sIt){resp["conf_streams"].append(sIt.key());}

    {
      std::lock_guard<std::mutex> guard(Controller::configMutex);
      if (!Controller::conf.is_active){return;}
      // add tags, if any
      if (Storage.isMember("tags") && Storage["tags"].isArray() && Storage["tags"].size()){resp["tags"] = Storage["tags"];}
      // Loop over connectors
      const JSON::Value &caps = capabilities["connectors"];
      jsonForEachConst(Storage["config"]["protocols"], prtcl){
        if (!(*prtcl).isMember("connector")){continue;}
        const std::string &cName = (*prtcl)["connector"].asStringRef();
        if (!(*prtcl).isMember("online") || (*prtcl)["online"].asInt() != 1){continue;}
        if (!caps.isMember(cName)){continue;}
        const JSON::Value &capa = caps[cName];
        if (!capa.isMember("optional") || !capa["optional"].isMember("port")){continue;}
        // We now know it's configured, online and has a listening port
        HTTP::URL outURL("HOST");
        // get the default port if none is set
        if (prtcl->isMember("port")){outURL.port = (*prtcl)["port"].asString();}
        if (!outURL.port.size()){outURL.port = capa["optional"]["port"]["default"].asString();}
        // set the protocol
        if (capa.isMember("protocol")){
          outURL.protocol = capa["protocol"].asString();
        }else{
          if (capa.isMember("methods") && capa["methods"][0u].isMember("handler")){
            outURL.protocol = capa["methods"][0u]["handler"].asStringRef();
          }
        }
        if (outURL.protocol.find(':') != std::string::npos){
          outURL.protocol.erase(outURL.protocol.find(':'));
        }
        // set the public access, if needed
        if (prtcl->isMember("pubaddr") && (*prtcl)["pubaddr"].asString().size()){
          HTTP::URL altURL((*prtcl)["pubaddr"].asString());
          outURL.protocol = altURL.protocol;
          if (altURL.host.size()){outURL.host = altURL.host;}
          outURL.port = altURL.port;
          outURL.path = altURL.path;
        }
        // Add the URL, if present
        if (capa.isMember("url_rel")){
          resp["outputs"][cName] = outURL.link("./" + capa["url_rel"].asStringRef()).getUrl();
        }

        // if this connector can be depended upon by other connectors, loop over the rest
        if (capa.isMember("provides")){
          const std::string &cProv = capa["provides"].asStringRef();
          jsonForEachConst(Storage["config"]["protocols"], chld){
            const std::string &child = (*chld)["connector"].asStringRef();
            if (!caps.isMember(child) || !caps[child].isMember("deps")){continue;}
            if (caps[child].isMember("deps") && caps[child]["deps"].asStringRef() == cProv &&
                caps[child].isMember("url_rel")){
              resp["outputs"][child] = outURL.link("./" + caps[child]["url_rel"].asStringRef()).getUrl();
            }
          }
        }
      }
    }

    if (jsonp.size()){H.Chunkify(jsonp + "(", conn);}
    H.Chunkify(resp.toString(), conn);
    if (jsonp.size()){H.Chunkify(");\n", conn);}
  }

  H.Chunkify("", conn);
  H.Clean();
}
