#pragma once
#include "fsm.h"

inline const char *panelStatus(const Fsm &fsm, bool calibrating, bool failed, bool stale) {
  if (fsm.state == FALL_ALERT) return fsm.test ? "TEST ALARM" : "FALL ALERT";
  if (calibrating) return "CALIBRATING";
  if (failed) return "CAL FAILED";
  if (stale) return "NO CSI";
  if (fsm.state == FALL_CANDIDATE) return "POSSIBLE FALL";
  if (fsm.state == MOTION) return "MOTION";
  if (fsm.state == PRESENCE) return "PRESENCE";
  return "EMPTY";
}

inline bool lampOn(uint32_t now, uint32_t lastPresence, bool live) {
  return live && lastPresence != 0 && now - lastPresence < 10000;
}
