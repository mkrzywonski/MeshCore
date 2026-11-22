#include "MyMesh.h"

// Trusted clock source: "set clock.source <pubkey>" names one node whose timestamps this repeater trusts.
// Whenever an authenticated packet from that node arrives with a timestamp (its signed adverts, or a
// login/request/CLI message/bot DM it sends us), the clock is stepped forward to it, within sane limits:
//
//  - Forward only. The mesh needs each node's timestamps to keep increasing, so the clock never goes back.
//  - Differences under CLOCK_SRC_MIN_STEP are ignored: they're just the time the packet spent in transit.
//  - Once our clock is set, a step is at most CLOCK_SRC_MAX_STEP, so a source that was set far into the
//    future by mistake can't drag us with it (we couldn't come back).
//  - If our clock is clearly unset (earlier than this firmware's build time, e.g. back at the 2024 default
//    after a reboot), any time from the build time up to CLOCK_SRC_MAX_AHEAD after it is accepted.
//
// Old packets replayed by someone else can't move a set clock: their timestamps are behind ours.
//
// Saved clock floor ("get clock.floor"): the last known good time is kept in flash (CLOCK_FLOOR_FILE), saved
// with every advert we send, at least hourly, and whenever the clock is set. It's a floor the clock never goes
// below, with or without a clock source:
//
//  - At boot, a clock earlier than the floor (a board without a clock chip, back at the 2024 default) is set
//    to just past it. Our first advert is then newer than the last one other nodes saw from us, so they don't
//    ignore it. The restored clock is still behind by however long we were off, so it's "provisional".
//  - A source time earlier than the floor is never accepted: a replayed old advert can't set us back.
//  - While the clock is unset or provisional, any source time from the floor up to CLOCK_SRC_MAX_AHEAD after it
//    is accepted (the 7-day limit would otherwise lock out the source after a long time off). The first accepted
//    step, a source time that matches ours, or an admin's 'time' / 'clock sync' confirms the clock.
//  - 'clkreboot' (which resets the clock to 2024) also deletes the floor: it's the way back from a clock that
//    was set far into the future by mistake. 'erase' deletes it too.

#define CLOCK_SRC_FILE      "/clock_src"
#define CLOCK_SRC_MIN_STEP  5                          // secs
#define CLOCK_SRC_MAX_STEP  (7UL * 24 * 3600)          // 7 days
#define CLOCK_SRC_MAX_AHEAD (10UL * 366 * 24 * 3600)   // ~10 years past the build time

static uint32_t buildTime() {
  static uint32_t t = 0;
  if (t == 0) t = DateTime(__DATE__, __TIME__).unixtime();
  return t;
}

static File clockSrcOpenWrite(FILESYSTEM* fs, const char* filename) {
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  fs->remove(filename);
  return fs->open(filename, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  return fs->open(filename, "w");
#else
  return fs->open(filename, "w", true);
#endif
}

void MyMesh::loadClockSource() {
  has_clock_src = false;
  if (!_fs->exists(CLOCK_SRC_FILE)) return;
#if defined(RP2040_PLATFORM)
  File file = _fs->open(CLOCK_SRC_FILE, "r");
#else
  File file = _fs->open(CLOCK_SRC_FILE);
#endif
  if (!file) return;
  has_clock_src = file.read(clock_src_key, PUB_KEY_SIZE) == PUB_KEY_SIZE;
  file.close();
}

void MyMesh::restoreClockFloor() {
  clock_floor = 0;
  clock_provisional = false;
  if (!_fs->exists(CLOCK_FLOOR_FILE)) return;
#if defined(RP2040_PLATFORM)
  File file = _fs->open(CLOCK_FLOOR_FILE, "r");
#else
  File file = _fs->open(CLOCK_FLOOR_FILE);
#endif
  if (!file) return;
  uint32_t t = 0;
  bool ok = file.read((uint8_t *)&t, sizeof(t)) == sizeof(t);
  file.close();
  if (!ok || t < buildTime()) return;   // nothing useful saved
  clock_floor = t;

  if (getRTCClock()->getCurrentTime() <= clock_floor) {
    getRTCClock()->setCurrentTime(clock_floor + 1);
    clock_provisional = true;
    MESH_DEBUG_PRINTLN("clock restored from saved floor: %lu", (unsigned long)clock_floor);
#ifdef REPEATER_BOT
    botLog("clock restored from saved floor (%lu)", (unsigned long)clock_floor);
#endif
  }
}

// Saves the current time as the floor, if the clock is set and has moved past the saved one.
void MyMesh::saveClockFloor() {
  uint32_t now = getRTCClock()->getCurrentTime();
  if (now < buildTime() || now <= clock_floor) return;
  File file = clockSrcOpenWrite(_fs, CLOCK_FLOOR_FILE);
  if (!file) return;
  if (file.write((const uint8_t *)&now, sizeof(now)) == sizeof(now)) clock_floor = now;
  file.close();
}

// Keeps the floor no more than an hour stale, even with adverts turned off.
void MyMesh::clockFloorLoop() {
  if (next_floor_check && !millisHasNowPassed(next_floor_check)) return;
  next_floor_check = futureMillis(60 * 1000);
  if (getRTCClock()->getCurrentTime() >= clock_floor + 3600) saveClockFloor();
}

// The clock is now known to be right (set by an admin or the clock source).
void MyMesh::clockConfirmed() {
  clock_provisional = false;
  saveClockFloor();
}

bool MyMesh::saveClockSource() {
  if (!has_clock_src) {
    if (_fs->exists(CLOCK_SRC_FILE)) _fs->remove(CLOCK_SRC_FILE);
    return true;
  }
  File file = clockSrcOpenWrite(_fs, CLOCK_SRC_FILE);
  if (!file) return false;
  bool ok = file.write(clock_src_key, PUB_KEY_SIZE) == PUB_KEY_SIZE;
  file.close();
  return ok;
}

void MyMesh::checkClockSource(const mesh::Identity& id, uint32_t timestamp, char via) {
  if (!has_clock_src || !id.matches(clock_src_key)) return;

  uint32_t now = getRTCClock()->getCurrentTime();
  clock_src_heard = now;
  clock_src_diff = (int32_t)(timestamp - now);
  clock_src_via = via;

  bool ok;
  if (now < buildTime() || clock_provisional) {   // our clock is unset, or only restored from the floor
    uint32_t floor = clock_floor > buildTime() ? clock_floor : buildTime();
    if (timestamp < floor) {
      ok = false;   // earlier than a time we already knew: an old packet, replayed
    } else if (timestamp <= now + CLOCK_SRC_MIN_STEP) {
      // not ahead of our restored clock: if it matches, the restored time was right (a short reboot)
      if (clock_provisional && timestamp + CLOCK_SRC_MIN_STEP >= now) clockConfirmed();
      return;
    } else {
      ok = timestamp - floor <= CLOCK_SRC_MAX_AHEAD;
    }
  } else if (timestamp > now + CLOCK_SRC_MIN_STEP) {
    ok = timestamp - now <= CLOCK_SRC_MAX_STEP;
  } else {
    return;   // in step (or behind, by transit time): nothing to do
  }
  if (!ok) {
    clock_src_rejects++;
    MESH_DEBUG_PRINTLN("clock source: rejected step of %ld s", (long)clock_src_diff);
    return;
  }

  getRTCClock()->setCurrentTime(timestamp);
  clockConfirmed();
  clock_src_heard = clock_src_synced = timestamp;
  clock_src_step = clock_src_diff;
  clock_src_diff = 0;
  clock_src_syncs++;
#ifdef REPEATER_BOT
  botLog("clock stepped %+ld s from clock source (%c)", (long)clock_src_step, via);
#endif
}

static const char* clockSrcVia(char via) {
  switch (via) {
    case 'A': return "advert";
    case 'L': return "login";
    case 'R': return "request";
    case 'M': return "message";
    case 'B': return "bot DM";
    default:  return "?";
  }
}

// "get clock.floor", "get clock.source" / "set clock.source <64 hex pubkey>|off"
bool MyMesh::handleClockSourceCommand(const char* command, char* reply) {
  if (strcmp(command, "get clock.floor") == 0) {
    if (clock_floor == 0) {
      strcpy(reply, "> none saved");
    } else {
      DateTime f(clock_floor);
      sprintf(reply, "> %02d:%02d - %d/%d/%d UTC%s", f.hour(), f.minute(), f.day(), f.month(), f.year(),
              clock_provisional ? ", clock restored from it at boot (not yet confirmed)" : "");
    }
    return true;
  }

  if (strcmp(command, "get clock.source") == 0) {
    if (!has_clock_src) {
      strcpy(reply, "> off");
      return true;
    }
    int n = sprintf(reply, "> ");
    mesh::Utils::toHex(&reply[n], clock_src_key, 8);
    n += 16;
    if (clock_src_heard == 0) {
      sprintf(&reply[n], "... not heard yet");
    } else {
      DateTime h(clock_src_heard);
      n += sprintf(&reply[n], "... heard %02d:%02d (%s, diff %+lds)", h.hour(), h.minute(),
                   clockSrcVia(clock_src_via), (long)clock_src_diff);
      if (clock_src_syncs > 0) {
        DateTime s(clock_src_synced);
        n += sprintf(&reply[n], ", stepped %lux, last %+lds at %02d:%02d", (unsigned long)clock_src_syncs,
                     (long)clock_src_step, s.hour(), s.minute());
      }
      if (clock_src_rejects > 0) sprintf(&reply[n], ", %lu rejected", (unsigned long)clock_src_rejects);
    }
    return true;
  }

  if (memcmp(command, "set clock.source ", 17) != 0) return false;
  const char* arg = &command[17];
  while (*arg == ' ') arg++;

  if (strcmp(arg, "off") == 0 || strcmp(arg, "-") == 0) {
    has_clock_src = false;
    strcpy(reply, saveClockSource() ? "OK - clock source off" : "ERR: could not save");
    return true;
  }
  uint8_t key[PUB_KEY_SIZE];
  if (strlen(arg) != PUB_KEY_SIZE * 2 || !mesh::Utils::fromHex(key, PUB_KEY_SIZE, arg)) {
    strcpy(reply, "ERR: need the full 64 hex char public key, or 'off'");
    return true;
  }
  if (self_id.matches(key)) {
    strcpy(reply, "ERR: that is this repeater");
    return true;
  }
  memcpy(clock_src_key, key, PUB_KEY_SIZE);
  has_clock_src = true;
  clock_src_heard = clock_src_synced = clock_src_syncs = clock_src_rejects = 0;
  clock_src_diff = clock_src_step = 0;
  if (!saveClockSource()) {
    strcpy(reply, "ERR: could not save");
    return true;
  }
  int n = sprintf(reply, "OK - clock source ");
  mesh::Utils::toHex(&reply[n], key, 8);
  strcpy(&reply[n + 16], "...");
  return true;
}
