#include OUTPUTTYPE
#include <mist/config.h>
#include <mist/defines.h>
#include <mist/socket.h>
#include <mist/stream.h>
#include <mist/util.h>

#include <iostream>
#include <signal.h>

void handleUSR1(int signum, siginfo_t *sigInfo, void *ignore){
  HIGH_MSG("USR1 received - triggering rolling restart");
  Util::Config::is_restarting = true;
  Util::logExitReason(ER_CLEAN_SIGNAL, "signal USR1");
  Util::Config::is_active = false;
}

int main(int argc, char *argv[]){
  DTSC::trackValidMask = TRACK_VALID_EXT_HUMAN;
  Util::redirectLogsIfNeeded();
  Util::Config conf(argv[0]);
  JSON::Value capa;
  mistOut::init(&conf, capa);
  if (!conf.parseArgs(argc, argv)) {
    INFO_MSG("Exit reason: %s", Util::exitReason);
    return 1;
  }

  if (conf.getBool("json")) {
    capa["version"] = PACKAGE_VERSION;
    std::cout << capa.toString() << std::endl;
    return -1;
  }

  {
    std::string defTrkSrt = conf.getString("default_track_sorting");
    if (!defTrkSrt.size()) {
      // defTrkSrt = Util::getGlobalConfig("default_track_sorting").asString();
    }
    if (defTrkSrt.size()) {
      if (defTrkSrt == "bps_lth") { Util::defaultTrackSortOrder = Util::TRKSORT_BPS_LTH; }
      if (defTrkSrt == "bps_htl") { Util::defaultTrackSortOrder = Util::TRKSORT_BPS_HTL; }
      if (defTrkSrt == "id_lth") { Util::defaultTrackSortOrder = Util::TRKSORT_ID_LTH; }
      if (defTrkSrt == "id_htl") { Util::defaultTrackSortOrder = Util::TRKSORT_ID_HTL; }
      if (defTrkSrt == "res_lth") { Util::defaultTrackSortOrder = Util::TRKSORT_RES_LTH; }
      if (defTrkSrt == "res_htl") { Util::defaultTrackSortOrder = Util::TRKSORT_RES_HTL; }
      if (defTrkSrt == "optimal") { Util::defaultTrackSortOrder = Util::TRKSORT_OPTIMAL; }
    }
  }

  conf.activate();
  if (conf.getString("connection_handler").size() || !mistOut::listenMode(&conf)) {
    {
      struct sigaction new_action;
      new_action.sa_handler = SIG_IGN;
      sigemptyset(&new_action.sa_mask);
      new_action.sa_flags = 0;
      sigaction(SIGUSR1, &new_action, NULL);
    }
    Socket::Connection S(STDOUT_FILENO, STDIN_FILENO);
    mistOut tmp(S, conf, capa);
    return tmp.run();
  }

  // Listening outputs with "-" as target serve a single connection in-process, from DTSC piped in
  // over stdin. Connection handlers are forked with the socket as stdin, so this cannot use those.
  if (conf.hasOption("target") && conf.getString("target") == "-") {
    Socket::Server srv(conf.getInteger("port"), conf.getString("interface"), false);
    if (!srv.connected()) {
      Util::logExitReason(ER_READ_START_FAILURE, "failed to open listening socket");
      return 1;
    }
    Socket::Connection S;
    while (conf.is_active && srv.connected() && !S) { S = srv.accept(); }
    srv.close();
    if (!S) { return 0; }
    mistOut tmp(S, conf, capa);
    return tmp.run();
  }

  {
    struct sigaction new_action;
    new_action.sa_sigaction = handleUSR1;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = 0;
    sigaction(SIGUSR1, &new_action, NULL);
  }

  mistOut::listener(conf, [&argc, &argv](Socket::Connection & S, Socket::Server &) {
    int sock = S.getSocket();
    int fdErr = STDERR_FILENO;
    char *const *childArgs = (char *const *)malloc(sizeof(char *) * (argc + 3));
    memcpy((void *)childArgs, argv, sizeof(char *) * argc);
    std::string sockHost = S.getHost();
    ((char **)childArgs)[argc] = (char *)"--connection_handler";
    ((char **)childArgs)[argc + 1] = (char *)sockHost.c_str();
    ((char **)childArgs)[argc + 2] = 0;

    pid_t child = Util::Procs::StartPiped(childArgs, &sock, &sock, &fdErr);
    Util::Procs::forget(child);
  });

  if (conf.is_restarting && Socket::checkTrueSocket(0)) {
    INFO_MSG("Reloading input while re-using server socket");
    execvp(argv[0], argv);
    FAIL_MSG("Error reloading: %s", strerror(errno));
  }

  INFO_MSG("Exit reason: %s", Util::exitReason);
  return 0;
}

