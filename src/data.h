#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include "ble_bridge.h"
#include "xfer.h"

struct TamaState {
  uint8_t  sessionsTotal;
  uint8_t  sessionsRunning;
  uint8_t  sessionsWaiting;
  bool     recentlyCompleted;
  uint32_t tokensToday;
  uint32_t lastUpdated;
  char     msg[24];
  bool     connected;
  char     lines[8][92];
  uint8_t  nLines;
  uint16_t lineGen;          // bumps when lines change — lets UI reset scroll
  char     promptId[40];     // pending permission request ID; empty = no prompt
  char     promptTool[20];
  char     promptHint[44];
  // AskUserQuestion: a multi-choice question from the desktop. nQuestionOptions
  // == 0 with non-empty questionId means "too many options, answer in app only".
  char     questionId[40];
  char     questionText[120];
  char     questionOptions[5][32];
  uint8_t  nQuestionOptions;
};

static const uint8_t QUESTION_MAX_OPTIONS = 5;

// ---------------------------------------------------------------------------
// Three modes, checked in priority order:
//   demo   → auto-cycle fake scenarios every 8s, ignore live data
//   live   → JSON arrived in the last 10s over USB or BT
//   asleep → no data, all zeros, "No Claude connected"
// ---------------------------------------------------------------------------

static uint32_t _lastLiveMs = 0;
static uint32_t _lastBtByteMs = 0;   // hasClient() lies; track actual BT traffic
static bool     _demoMode   = false;
static uint8_t  _demoIdx    = 0;
static uint32_t _demoNext   = 0;

struct _Fake { const char* n; uint8_t t,r,w; bool c; uint32_t tok; };
static const _Fake _FAKES[] = {
  {"asleep",0,0,0,false,0}, {"one idle",1,0,0,false,12000},
  {"busy",4,3,0,false,89000}, {"attention",2,1,1,false,45000},
  {"completed",1,0,0,true,142000},
};

inline void dataSetDemo(bool on) {
  _demoMode = on;
  if (on) { _demoIdx = 0; _demoNext = millis(); }
}
inline bool dataDemo() { return _demoMode; }

inline bool dataConnected() {
  return _lastLiveMs != 0 && (millis() - _lastLiveMs) <= 30000;
}

inline bool dataBtActive() {
  // Desktop's idle keepalive is ~10s; give it 1.5x headroom.
  return _lastBtByteMs != 0 && (millis() - _lastBtByteMs) <= 15000;
}

inline const char* dataScenarioName() {
  if (_demoMode) return _FAKES[_demoIdx].n;
  if (dataConnected()) return dataBtActive() ? "bt" : "usb";
  return "none";
}

// Set true once the bridge sends a time sync — until then the RTC may
// hold whatever was on the coin cell (or 2000-01-01 if it lost power).
static bool _rtcValid = false;
inline bool dataRtcValid() { return _rtcValid; }

// Cache of the most recent AskUserQuestion tool_use, captured from
// evt:turn events. The desktop sends the heartbeat's `prompt` with
// tool="AskUserQuestion" and an empty hint — the actual question text and
// options live in the preceding turn event. We stash them here and join
// them when the matching prompt arrives.
struct _AskCache {
  bool    valid;
  char    toolUseId[40];
  char    text[120];
  char    options[QUESTION_MAX_OPTIONS][32];
  uint8_t nOptions;
};
static _AskCache _askCache = {};

static void _applyJson(const char* line, TamaState* out) {
  JsonDocument doc;
  if (deserializeJson(doc, line)) return;
  if (xferCommand(doc)) { _lastLiveMs = millis(); return; }

  // evt:turn events carry the SDK content array. Scan tool_use blocks for
  // AskUserQuestion and cache the latest one so a subsequent
  // prompt:{tool:"AskUserQuestion"} can be rendered as a real question.
  const char* evt = doc["evt"];
  if (evt && strcmp(evt, "turn") == 0) {
    JsonArray content = doc["content"];
    if (!content.isNull()) {
      for (JsonVariant block : content) {
        const char* btype = block["type"];
        const char* bname = block["name"];
        if (btype && strcmp(btype, "tool_use") == 0 && bname && strcmp(bname, "AskUserQuestion") == 0) {
          const char* tuid = block["id"];
          JsonArray qs = block["input"]["questions"];
          if (!qs.isNull() && qs.size() >= 1) {
            JsonObject q0 = qs[0];
            const char* qtext = q0["question"];
            JsonArray opts = q0["options"];
            _askCache.valid = true;
            strncpy(_askCache.toolUseId, tuid ? tuid : "", sizeof(_askCache.toolUseId)-1);
            _askCache.toolUseId[sizeof(_askCache.toolUseId)-1] = 0;
            strncpy(_askCache.text, qtext ? qtext : "", sizeof(_askCache.text)-1);
            _askCache.text[sizeof(_askCache.text)-1] = 0;
            uint8_t n = 0;
            if (!opts.isNull()) {
              for (JsonVariant o : opts) {
                if (n >= QUESTION_MAX_OPTIONS) { n = 0; break; }   // overflow → "answer in app"
                const char* lbl = o["label"];
                strncpy(_askCache.options[n], lbl ? lbl : "", sizeof(_askCache.options[n])-1);
                _askCache.options[n][sizeof(_askCache.options[n])-1] = 0;
                n++;
              }
            }
            _askCache.nOptions = n;
          }
        }
      }
    }
    _lastLiveMs = millis();
    return;
  }

  // Bridge sends {"time":[epoch_sec, tz_offset_sec]}; gmtime_r on the
  // adjusted epoch yields local components including weekday.
  JsonArray t = doc["time"];
  if (!t.isNull() && t.size() == 2) {
    time_t local = (time_t)t[0].as<uint32_t>() + (int32_t)t[1];
    appRtcSynced(local);
    _rtcValid = true;
    _lastLiveMs = millis();
    return;
  }

  out->sessionsTotal     = doc["total"]     | out->sessionsTotal;
  out->sessionsRunning   = doc["running"]   | out->sessionsRunning;
  out->sessionsWaiting   = doc["waiting"]   | out->sessionsWaiting;
  out->recentlyCompleted = doc["completed"] | false;
  uint32_t bridgeTokens = doc["tokens"] | 0;
  if (doc["tokens"].is<uint32_t>()) statsOnBridgeTokens(bridgeTokens);
  out->tokensToday = doc["tokens_today"] | out->tokensToday;
  const char* m = doc["msg"];
  if (m) { strncpy(out->msg, m, sizeof(out->msg)-1); out->msg[sizeof(out->msg)-1]=0; }
  JsonArray la = doc["entries"];
  if (!la.isNull()) {
    uint8_t n = 0;
    for (JsonVariant v : la) {
      if (n >= 8) break;
      const char* s = v.as<const char*>();
      strncpy(out->lines[n], s ? s : "", 91); out->lines[n][91]=0;
      n++;
    }
    if (n != out->nLines || (n > 0 && strcmp(out->lines[n-1], out->msg) != 0)) {
      out->lineGen++;
    }
    out->nLines = n;
  }
  JsonObject pr = doc["prompt"];
  if (!pr.isNull()) {
    const char* pid = pr["id"]; const char* pt = pr["tool"]; const char* ph = pr["hint"];
    // AskUserQuestion arrives as a `prompt` (so the desktop's existing
    // permission-prompt machinery owns the lifecycle) but with empty hint
    // and tool="AskUserQuestion". Promote it to the question UI using
    // the cached tool_use content from the preceding evt:turn.
    bool isAskQuestion = pt && strcmp(pt, "AskUserQuestion") == 0;
    bool sameAsActiveQuestion = isAskQuestion && pid && out->questionId[0]
                              && strcmp(pid, out->questionId) == 0;
    if (isAskQuestion && _askCache.valid) {
      strncpy(out->questionId, pid ? pid : "", sizeof(out->questionId)-1);
      out->questionId[sizeof(out->questionId)-1] = 0;
      strncpy(out->questionText, _askCache.text, sizeof(out->questionText)-1);
      out->questionText[sizeof(out->questionText)-1] = 0;
      for (uint8_t i = 0; i < _askCache.nOptions; i++) {
        strncpy(out->questionOptions[i], _askCache.options[i], sizeof(out->questionOptions[i])-1);
        out->questionOptions[i][sizeof(out->questionOptions[i])-1] = 0;
      }
      out->nQuestionOptions = _askCache.nOptions;
      // Clear approval-prompt fields so drawHUD picks the question screen.
      out->promptId[0] = 0; out->promptTool[0] = 0; out->promptHint[0] = 0;
      // Cache has now been bound to a prompt. Invalidate so the next
      // AskUserQuestion has to set its own fresh cache via evt:turn — a
      // stale cache must never be joined to a different prompt id.
      _askCache.valid = false;
    } else if (sameAsActiveQuestion) {
      // Repeated heartbeat for a question we already promoted on a
      // previous tick. Keep the question UI; clear approval fields.
      out->promptId[0] = 0; out->promptTool[0] = 0; out->promptHint[0] = 0;
    } else {
      strncpy(out->promptId,   pid ? pid : "", sizeof(out->promptId)-1);   out->promptId[sizeof(out->promptId)-1]=0;
      strncpy(out->promptTool, pt  ? pt  : "", sizeof(out->promptTool)-1); out->promptTool[sizeof(out->promptTool)-1]=0;
      strncpy(out->promptHint, ph  ? ph  : "", sizeof(out->promptHint)-1); out->promptHint[sizeof(out->promptHint)-1]=0;
      // If we got an AskUserQuestion prompt without a cache (turn event
      // arrived too late, was >4KB, or got dropped) — the firmware has
      // no question content to show. Fall back to the approval UI; the
      // user can still answer in-app.
    }
  } else {
    out->promptId[0] = 0; out->promptTool[0] = 0; out->promptHint[0] = 0;
    // No prompt → the AskUserQuestion (if any) is over. Clear question
    // state. We do NOT clear _askCache here — the cache is set by an
    // evt:turn that arrives BEFORE the matching prompt heartbeat, and
    // unrelated heartbeats without prompts can interleave between the
    // two. Cache is invalidated when joined to a prompt or replaced by a
    // newer turn event.
    out->questionId[0] = 0; out->questionText[0] = 0; out->nQuestionOptions = 0;
  }

  // Top-level `question` object: an alternate desktop protocol shape we
  // also accept (cleaner than AskUserQuestion-via-prompt, but no current
  // desktop sends it). Wins over the prompt-path if both somehow appear.
  JsonObject qu = doc["question"];
  if (!qu.isNull()) {
    const char* qid = qu["id"];
    const char* qtx = qu["text"];
    strncpy(out->questionId,   qid ? qid : "", sizeof(out->questionId)-1);   out->questionId[sizeof(out->questionId)-1]=0;
    strncpy(out->questionText, qtx ? qtx : "", sizeof(out->questionText)-1); out->questionText[sizeof(out->questionText)-1]=0;
    JsonArray opts = qu["options"];
    uint8_t n = 0;
    if (!opts.isNull() && opts.size() <= QUESTION_MAX_OPTIONS) {
      for (JsonVariant v : opts) {
        if (n >= QUESTION_MAX_OPTIONS) break;
        const char* s = v.as<const char*>();
        strncpy(out->questionOptions[n], s ? s : "", sizeof(out->questionOptions[n])-1);
        out->questionOptions[n][sizeof(out->questionOptions[n])-1] = 0;
        n++;
      }
    }
    out->nQuestionOptions = n;
  }
  out->lastUpdated = millis();
  _lastLiveMs = millis();
}

template<size_t N>
struct _LineBuf {
  char buf[N];
  uint16_t len = 0;
  void feed(Stream& s, TamaState* out) {
    while (s.available()) {
      char c = s.read();
      if (c == '\n' || c == '\r') {
        if (len > 0) { buf[len]=0; if (buf[0]=='{') _applyJson(buf, out); len=0; }
      } else if (len < N-1) {
        buf[len++] = c;
      }
    }
  }
};

static _LineBuf<1024> _usbLine, _btLine;

inline void dataPoll(TamaState* out) {
  uint32_t now = millis();

  if (_demoMode) {
    if (now >= _demoNext) { _demoIdx = (_demoIdx + 1) % 5; _demoNext = now + 8000; }
    const _Fake& s = _FAKES[_demoIdx];
    out->sessionsTotal=s.t; out->sessionsRunning=s.r; out->sessionsWaiting=s.w;
    out->recentlyCompleted=s.c; out->tokensToday=s.tok; out->lastUpdated=now;
    out->connected = true;
    snprintf(out->msg, sizeof(out->msg), "demo: %s", s.n);
    return;
  }

  _usbLine.feed(Serial, out);
  // BLE ring buffer is drained manually since it's not a Stream.
  while (bleAvailable()) {
    int c = bleRead();
    if (c < 0) break;
    _lastBtByteMs = millis();
    if (c == '\n' || c == '\r') {
      if (_btLine.len > 0) {
        _btLine.buf[_btLine.len] = 0;
        if (_btLine.buf[0] == '{') _applyJson(_btLine.buf, out);
        _btLine.len = 0;
      }
    } else if (_btLine.len < sizeof(_btLine.buf) - 1) {
      _btLine.buf[_btLine.len++] = (char)c;
    }
  }

  out->connected = dataConnected();
  if (!out->connected) {
    out->sessionsTotal=0; out->sessionsRunning=0; out->sessionsWaiting=0;
    out->recentlyCompleted=false; out->lastUpdated=now;
    out->questionId[0] = 0; out->questionText[0] = 0; out->nQuestionOptions = 0;
    strncpy(out->msg, "No Claude connected", sizeof(out->msg)-1);
    out->msg[sizeof(out->msg)-1]=0;
  }
}
