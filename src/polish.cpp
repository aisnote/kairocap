#include "polish.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "json.h"

namespace sc {
namespace {

// ------------------------------------------------------------ data model

struct RectD {
  double l = 0, t = 0, r = 0, b = 0;
  double W() const { return r - l; }
  double H() const { return b - t; }
  bool Valid() const { return r > l && b > t; }
  double Cx() const { return (l + r) / 2; }
  double Cy() const { return (t + b) / 2; }
};

struct Sample {
  double t, x, y;
};
struct Button {
  double t, x, y;
  int button;
  bool down, onRec;
  int64_t id;
};
struct CursorChange {
  double t;
  std::string id;  // cursor id from cursors.jsonl, or "hidden"
};
struct Shape {
  std::string id, file;
  double hx = 0, hy = 0, w = 0, h = 0;
};
struct VideoFile {
  std::string file;
  double t0 = 0, t1 = 0;                       // timeline span (seconds)
  std::vector<std::pair<double, bool>> frames; // (t, image changed)
};
struct AudioFile {
  std::string file, source;
  double t0 = 0, dur = 0;
  std::vector<bool> active;  // per 100 ms window
};
struct Piece {  // a part of one video file placed on the output timeline
  int file;
  double s0, s1, rate, o0;
  double Len() const { return (s1 - s0) / rate; }
};
struct Target {
  double t, x, y;  // output time, stage position
};
struct Shot {
  double a, b, z;
  std::vector<Target> targets;
};

struct Session {
  double fps = 30;
  RectD mon;
  double W = 0, H = 0, dpiScale = 1;
  std::vector<VideoFile> videos;
  std::vector<Sample> moves;
  std::vector<Button> buttons;
  std::vector<double> inputTimes;   // every mouse / keyboard event
  std::vector<double> significant;  // clicks, wheel, keys
  std::vector<double> keys;
  std::vector<CursorChange> cursor;
  std::vector<Shape> shapes;
  std::map<int64_t, RectD> elementRect;           // UI element under a click (by event id)
  std::vector<std::pair<double, RectD>> focus;    // focused element while typing
  std::vector<AudioFile> audio;
};

std::string ReadAll(const std::wstring& path) {
  std::string s;
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return s;
  char buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
  fclose(f);
  return s;
}

std::vector<std::string> Lines(const std::string& s) {
  std::vector<std::string> out;
  size_t a = 0;
  while (a < s.size()) {
    size_t b = s.find('\n', a);
    if (b == std::string::npos) b = s.size();
    std::string line = s.substr(a, b - a);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty()) out.push_back(line);
    a = b + 1;
  }
  return out;
}

RectD RectFrom(const JVal& a, const RectD& origin) {
  RectD r;
  if (a.Size() == 4) {
    r.l = a.At(0).Num() - origin.l;
    r.t = a.At(1).Num() - origin.t;
    r.r = a.At(2).Num() - origin.l;
    r.b = a.At(3).Num() - origin.t;
  }
  return r;
}

int ButtonIndex(const std::string& b) {
  if (b == "left") return 0;
  if (b == "right") return 1;
  if (b == "middle") return 2;
  return 3;
}

// Marks 100 ms windows whose RMS is above about -40 dBFS.
bool LoadWavActivity(const std::wstring& path, AudioFile* a) {
  std::string d = ReadAll(path);
  if (d.size() < 44 || memcmp(d.data(), "RIFF", 4) || memcmp(d.data() + 8, "WAVE", 4)) return false;
  uint16_t ch = 0, bits = 0;
  uint32_t rate = 0;
  size_t off = 12, dataOff = 0, dataLen = 0;
  while (off + 8 <= d.size()) {
    uint32_t len;
    memcpy(&len, d.data() + off + 4, 4);
    if (!memcmp(d.data() + off, "fmt ", 4) && off + 24 <= d.size()) {
      memcpy(&ch, d.data() + off + 10, 2);
      memcpy(&rate, d.data() + off + 12, 4);
      memcpy(&bits, d.data() + off + 22, 2);
    } else if (!memcmp(d.data() + off, "data", 4)) {
      dataOff = off + 8;
      dataLen = std::min<size_t>(len, d.size() - dataOff);
      break;
    }
    off += 8 + len + (len & 1);
  }
  if (!dataOff || !rate || !ch || bits != 16) return false;
  const int16_t* s = reinterpret_cast<const int16_t*>(d.data() + dataOff);
  const size_t frames = dataLen / (2 * ch);
  a->dur = static_cast<double>(frames) / rate;
  const size_t win = rate / 10;
  for (size_t w = 0; w * win < frames; ++w) {
    double sum = 0;
    size_t n = 0;
    for (size_t i = w * win; i < std::min(frames, (w + 1) * win); ++i)
      for (int c = 0; c < ch; ++c, ++n) {
        double v = s[i * ch + c] / 32768.0;
        sum += v * v;
      }
    a->active.push_back(n && std::sqrt(sum / n) > 0.01);
  }
  return true;
}

bool LoadSession(const std::wstring& dir, Session* S, std::string* err) {
  JVal meta;
  if (!ParseJson(ReadAll(dir + L"\\session.json"), &meta)) {
    *err = "cannot read session.json";
    return false;
  }
  S->fps = meta["config"]["video_fps"].Num(30);
  const JVal& mons = meta["monitors"];
  const JVal* rec = mons.Size() ? &mons.At(0) : nullptr;
  for (size_t i = 0; i < mons.Size(); ++i)
    if (mons.At(i)["recorded"].Bool()) rec = &mons.At(i);
  if (!rec) {
    *err = "session.json has no monitor";
    return false;
  }
  S->mon = RectFrom((*rec)["rect"], RectD{});
  S->W = S->mon.W();
  S->H = S->mon.H();
  S->dpiScale = (*rec)["dpi"].Num(96) / 96.0;

  // video_index.csv: t_us,segment,file,video_frame,pts_us,changed,present_t_us,dropped
  std::map<std::string, int> fileIndex;
  for (const std::string& line : Lines(ReadAll(dir + L"\\video_index.csv"))) {
    std::vector<std::string> c;
    size_t a = 0;
    for (;;) {
      size_t b = line.find(',', a);
      c.push_back(line.substr(a, b == std::string::npos ? std::string::npos : b - a));
      if (b == std::string::npos) break;
      a = b + 1;
    }
    if (c.size() < 6 || c[0] == "t_us") continue;
    const std::string& file = c[2];
    if (file.size() < 4 || file.compare(file.size() - 4, 4, ".mp4") != 0) continue;  // drops / PNG fallback
    const double t = atof(c[0].c_str()) / 1e6, pts = atof(c[4].c_str()) / 1e6;
    auto it = fileIndex.find(file);
    if (it == fileIndex.end()) {
      it = fileIndex.emplace(file, static_cast<int>(S->videos.size())).first;
      S->videos.emplace_back();
      S->videos.back().file = file;
      S->videos.back().t0 = t - pts;
    }
    VideoFile& v = S->videos[it->second];
    v.frames.push_back({t, c[5] == "1"});
    v.t1 = std::max(v.t1, t + 1.0 / S->fps);
  }
  if (S->videos.empty()) {
    *err = "no video frames in video_index.csv";
    return false;
  }
  std::sort(S->videos.begin(), S->videos.end(), [](const VideoFile& a, const VideoFile& b) { return a.t0 < b.t0; });

  for (const std::string& line : Lines(ReadAll(dir + L"\\cursors.jsonl"))) {
    JVal j;
    if (!ParseJson(line, &j)) continue;
    Shape sh;
    sh.id = j["id"].Str();
    sh.file = j["file"].Str();
    sh.hx = j["hotspot"].At(0).Num();
    sh.hy = j["hotspot"].At(1).Num();
    sh.w = j["width"].Num();
    sh.h = j["height"].Num();
    if (!sh.file.empty() && sh.w > 0) S->shapes.push_back(sh);
  }

  const RectD& m = S->mon;
  for (const std::string& line : Lines(ReadAll(dir + L"\\events.jsonl"))) {
    JVal j;
    if (!ParseJson(line, &j)) continue;
    const std::string type = j["type"].Str();
    const double t = j["t_us"].Num() / 1e6;
    if (type == "move") {
      S->moves.push_back({t, j["x"].Num() - m.l, j["y"].Num() - m.t});
      S->inputTimes.push_back(t);
    } else if (type == "down" || type == "up") {
      Button b{t, j["x"].Num() - m.l, j["y"].Num() - m.t, ButtonIndex(j["button"].Str()), type == "down",
               j["on_recorded_monitor"].Bool(true), static_cast<int64_t>(j["id"].Num(-1))};
      S->buttons.push_back(b);
      S->moves.push_back({t, b.x, b.y});
      S->inputTimes.push_back(t);
      S->significant.push_back(t);
    } else if (type == "wheel") {
      S->inputTimes.push_back(t);
      S->significant.push_back(t);
    } else if (type == "key_down" || type == "key_up") {
      S->inputTimes.push_back(t);
      if (type == "key_down") {
        S->significant.push_back(t);
        S->keys.push_back(t);
      }
    } else if (type == "cursor") {
      S->cursor.push_back({t, j["cursor"].Str()});
    } else if (type == "element") {
      RectD r = RectFrom(j["uia"]["element"]["rect"], m);
      if (r.Valid()) S->elementRect[static_cast<int64_t>(j["uia"]["event_id"].Num(-1))] = r;
    } else if (type == "focus") {
      RectD r = RectFrom(j["uia"]["element"]["rect"], m);
      if (r.Valid()) S->focus.push_back({t, r});
    } else if (type == "audio_start") {
      AudioFile a;
      a.file = j["audio"]["file"].Str();
      a.source = j["audio"]["source"].Str();
      a.t0 = t;
      if (!a.file.empty() && LoadWavActivity(dir + L"\\" + FromUtf8(a.file), &a)) S->audio.push_back(a);
    }
  }
  auto byT = [](const auto& a, const auto& b) { return a.t < b.t; };
  std::stable_sort(S->moves.begin(), S->moves.end(), byT);
  std::stable_sort(S->buttons.begin(), S->buttons.end(), byT);
  std::stable_sort(S->cursor.begin(), S->cursor.end(), byT);
  std::sort(S->inputTimes.begin(), S->inputTimes.end());
  std::sort(S->significant.begin(), S->significant.end());
  return true;
}

// ------------------------------------------------------------- timeline

struct Timeline {
  std::vector<Piece> pieces;
  double total = 0;
  int cuts = 0, speedUps = 0;

  double SrcToOut(double t) const {
    for (const Piece& p : pieces) {
      if (t < p.s0) return p.o0;
      if (t <= p.s1) return p.o0 + (t - p.s0) / p.rate;
    }
    return total;
  }
  double OutToSrc(double T) const {
    for (const Piece& p : pieces)
      if (T < p.o0 + p.Len()) return p.s0 + std::max(0.0, T - p.o0) * p.rate;
    return pieces.empty() ? 0 : pieces.back().s1;
  }
};

// Busy intervals: input events (as points) and windows with sound.
std::vector<std::pair<double, double>> BusyIntervals(const Session& S) {
  std::vector<std::pair<double, double>> busy;
  for (double t : S.inputTimes) busy.push_back({t, t});
  for (const AudioFile& a : S.audio)
    for (size_t w = 0; w < a.active.size(); ++w)
      if (a.active[w]) busy.push_back({a.t0 + w * 0.1, a.t0 + (w + 1) * 0.1});
  std::sort(busy.begin(), busy.end());
  return busy;
}

Timeline BuildTimeline(const Session& S, const PolishOptions& o) {
  Timeline tl;
  const auto busy = BusyIntervals(S);
  double head = -1e18, tail = 1e18;
  if (o.trimEnds) {
    double first = 1e18, last = -1e18, lastSound = -1e18;
    for (double t : S.significant) first = std::min(first, t), last = std::max(last, t);
    for (const AudioFile& a : S.audio)
      for (size_t w = 0; w < a.active.size(); ++w)
        if (a.active[w]) {
          first = std::min(first, a.t0 + w * 0.1);
          lastSound = std::max(lastSound, a.t0 + (w + 1) * 0.1);
        }
    last = std::max(last, lastSound);
    if (first <= last) {
      head = first - 1.5;
      tail = last + 1.5;
      // After the last click / key (and no sound after it) the mouse usually heads for the 结束 button: end when it
      // starts moving again, keeping 0.6 - 1.5 s.
      if (lastSound < last)
        for (const Sample& m : S.moves)
          if (m.t > last + 0.3) {
            tail = std::clamp(m.t, last + 0.6, last + 1.5);
            break;
          }
    }
  }
  const double pad = 0.4;
  double out = 0;
  auto add = [&](int f, double s0, double s1, double rate) {
    if (s1 - s0 < 1e-3) return;
    tl.pieces.push_back({f, s0, s1, rate, out});
    out += (s1 - s0) / rate;
  };
  for (int f = 0; f < static_cast<int>(S.videos.size()); ++f) {
    const VideoFile& v = S.videos[f];
    const double a = std::max(v.t0, head), b = std::min(v.t1, tail);
    if (b - a < 0.05) continue;
    // Idle stretches inside [a, b].
    std::vector<std::pair<double, double>> idle;
    if (o.idleMode != "off") {
      double cursor = a;
      for (const auto& iv : busy) {
        if (iv.second < a) continue;
        if (iv.first > b) break;
        if (iv.first - cursor >= o.idleMinSeconds) idle.push_back({cursor, iv.first});
        cursor = std::max(cursor, iv.second);
      }
      if (b - cursor >= o.idleMinSeconds) idle.push_back({cursor, b});
    }
    double pos = a;
    for (const auto& iv : idle) {
      const double ia = std::max(iv.first + pad, pos), ib = iv.second - pad;
      if (ib - ia < 0.5) continue;
      bool still = true;
      for (const auto& fr : v.frames)
        if (fr.first > ia && fr.first < ib && fr.second) {
          still = false;
          break;
        }
      const bool cut = o.idleMode == "cut" || (o.idleMode == "auto" && still);
      add(f, pos, ia, 1.0);
      if (cut) {
        ++tl.cuts;
      } else {
        // Long idle stretches go faster so none lasts more than ~3 s.
        const double rate = std::clamp(std::max(o.idleSpeed, (ib - ia) / 3.0), 1.0, 10.0);
        add(f, ia, ib, rate);
        ++tl.speedUps;
      }
      pos = ib;
    }
    add(f, pos, b, 1.0);
  }
  tl.total = out;
  return tl;
}

// ------------------------------------------------------- cursor + camera

std::pair<double, double> PosAt(const std::vector<Sample>& m, double t, double W, double H) {
  if (m.empty()) return {W / 2, H / 2};
  if (t <= m.front().t) return {m.front().x, m.front().y};
  if (t >= m.back().t) return {m.back().x, m.back().y};
  auto it = std::upper_bound(m.begin(), m.end(), t, [](double v, const Sample& s) { return v < s.t; });
  const Sample& b = *it;
  const Sample& a = *(it - 1);
  const double u = b.t > a.t ? (t - a.t) / (b.t - a.t) : 1;
  return {a.x + (b.x - a.x) * u, a.y + (b.y - a.y) * u};
}

// Critically damped spring, implicit Euler (stable for any dt).
void Spring(double& x, double& v, double target, double omega, double dt) {
  const double f = 1 + 2 * dt * omega, oo = omega * omega, hoo = dt * oo, hhoo = dt * hoo;
  const double inv = 1.0 / (f + hhoo);
  const double nx = (f * x + dt * v + hhoo * target) * inv;
  const double nv = (v + hoo * (target - x)) * inv;
  x = nx;
  v = nv;
}

double FitZoom(const RectD& r, double W, double H, double zmax, double fill) {
  if (!r.Valid()) return zmax;
  return std::clamp(std::min(W * fill / r.W(), H * fill / r.H()), 1.2, zmax);
}

std::vector<Shot> BuildShots(const Session& S, const Timeline& tl, const PolishOptions& o) {
  std::vector<Shot> shots;
  if (!o.autoZoom || o.zoom <= 1.01) return shots;
  // Clicks
  std::vector<const Button*> clicks;
  for (const Button& b : S.buttons)
    if (b.down && b.onRec && b.button <= 2) clicks.push_back(&b);
  for (size_t i = 0; i < clicks.size();) {
    Shot s;
    s.z = o.zoom;
    size_t j = i;
    double last = tl.SrcToOut(clicks[i]->t);
    for (; j < clicks.size(); ++j) {
      const double oT = tl.SrcToOut(clicks[j]->t);
      if (j > i && oT - last > 3.0) break;
      last = oT;
      double x = clicks[j]->x, y = clicks[j]->y;
      auto er = S.elementRect.find(clicks[j]->id);
      if (er != S.elementRect.end()) {
        const RectD& r = er->second;
        // Centre on the clicked control when it fits in the zoomed view.
        if (r.W() * o.zoom <= S.W * 0.9 && r.H() * o.zoom <= S.H * 0.9) {
          x = r.Cx();
          y = r.Cy();
        } else if (r.W() < S.W * 0.8 && r.H() < S.H * 0.8 && j == i) {
          s.z = std::min(s.z, FitZoom(r, S.W, S.H, o.zoom, 0.9));
          x = r.Cx();
          y = r.Cy();
        }
      }
      s.targets.push_back({oT, x, y});
    }
    s.a = s.targets.front().t - 0.6;
    s.b = s.targets.back().t + 1.4;
    shots.push_back(s);
    i = j;
  }
  // Typing, when keyboard activity and the focused element were recorded.
  for (size_t i = 0; i < S.keys.size();) {
    size_t j = i + 1;
    while (j < S.keys.size() && S.keys[j] - S.keys[j - 1] <= 1.5) ++j;
    const double k0 = S.keys[i], k1 = S.keys[j - 1];
    const RectD* fr = nullptr;
    for (const auto& f : S.focus)
      if (f.first >= k0 - 1.0 && f.first <= k1) fr = &f.second;
    if (fr && fr->W() < S.W * 0.9 && fr->H() < S.H * 0.9) {
      Shot s;
      s.z = FitZoom(*fr, S.W, S.H, o.zoom, 0.8);
      const double a = tl.SrcToOut(k0);
      s.targets.push_back({a, fr->Cx(), fr->Cy()});
      s.a = a - 0.4;
      s.b = tl.SrcToOut(k1) + 1.2;
      shots.push_back(s);
    }
    i = j;
  }
  // The film ends on the whole screen: every shot is over 0.9 s before the end (the zoom-out takes ~0.6 s).
  for (Shot& s : shots) s.b = std::min(s.b, tl.total - 0.9);
  shots.erase(std::remove_if(shots.begin(), shots.end(), [](const Shot& s) { return s.b <= s.a; }), shots.end());
  std::sort(shots.begin(), shots.end(), [](const Shot& a, const Shot& b) { return a.a < b.a; });
  std::vector<Shot> merged;
  for (Shot& s : shots) {
    if (!merged.empty() && s.a <= merged.back().b) {
      Shot& m = merged.back();
      m.b = std::max(m.b, s.b);
      m.z = std::min(m.z, s.z);
      m.targets.insert(m.targets.end(), s.targets.begin(), s.targets.end());
      std::sort(m.targets.begin(), m.targets.end(), [](const Target& a, const Target& b) { return a.t < b.t; });
    } else {
      merged.push_back(s);
    }
  }
  return merged;
}

struct Tracks {
  int n = 0;
  std::vector<float> x, y, z, cx, cy;
  std::vector<int> shape;   // index into the cursor element list, -1 = hidden
  std::string pressed;      // '0' / '1' per frame
};

Tracks BuildTracks(const Session& S, const Timeline& tl, const std::vector<Shot>& shots,
                   const std::vector<int>& shapeOfCursorId, const std::vector<std::string>& cursorIds,
                   const PolishOptions& o) {
  Tracks k;
  const double fps = S.fps, dt = 1.0 / fps;
  k.n = std::max(1, static_cast<int>(std::ceil(tl.total * fps - 1e-6)));
  const double h = o.cursorSmoothMs / 1000.0 / 4;
  size_t btn = 0, cur = 0;
  int pressed = 0;
  int shape = S.cursor.empty() ? 0 : -1;
  double lz = 0, vz = 0, cx = S.W / 2, vx = 0, cy = S.H / 2, vy = 0;
  size_t shot = 0;
  for (int i = 0; i < k.n; ++i) {
    const double T = i * dt;
    const double src = tl.OutToSrc(T);
    // Cursor position: centred moving average (no lag).
    double px = 0, py = 0;
    for (int q = -2; q <= 2; ++q) {
      auto p = PosAt(S.moves, src + q * h, S.W, S.H);
      px += p.first;
      py += p.second;
    }
    px /= 5;
    py /= 5;
    while (btn < S.buttons.size() && S.buttons[btn].t <= src) {
      const Button& b = S.buttons[btn++];
      pressed = b.down ? pressed | (1 << b.button) : pressed & ~(1 << b.button);
    }
    while (cur < S.cursor.size() && S.cursor[cur].t <= src) {
      const std::string& id = S.cursor[cur++].id;
      shape = id == "hidden" ? -1 : 0;  // 0 = built-in arrow when the shape is unknown
      for (size_t c = 0; c < cursorIds.size(); ++c)
        if (cursorIds[c] == id) shape = shapeOfCursorId[c];
    }
    // Camera target.
    while (shot < shots.size() && shots[shot].b < T) ++shot;
    double zT = 1, xT = S.W / 2, yT = S.H / 2;
    if (shot < shots.size() && shots[shot].a <= T) {
      const Shot& s = shots[shot];
      zT = s.z;
      const Target* tg = &s.targets.front();
      for (const Target& t : s.targets)
        if (t.t <= T + 0.35) tg = &t;  // arrive slightly before each click
      xT = tg->x;
      yT = tg->y;
      // Keep the cursor inside the inner 75% of the zoomed view.
      const double hw = S.W / (2 * zT) * 0.75, hh = S.H / (2 * zT) * 0.75;
      if (px < xT - hw) xT = px + hw;
      if (px > xT + hw) xT = px - hw;
      if (py < yT - hh) yT = py + hh;
      if (py > yT + hh) yT = py - hh;
    }
    if (i == 0) {
      lz = std::log(zT);
      cx = xT;
      cy = yT;
    } else {
      Spring(lz, vz, std::log(zT), 7.0, dt);
      Spring(cx, vx, xT, 6.0, dt);
      Spring(cy, vy, yT, 6.0, dt);
    }
    const double z = std::clamp(std::exp(lz), 1.0, std::max(1.0, o.zoom));
    const double hw = S.W / (2 * z), hh = S.H / (2 * z);
    k.x.push_back(static_cast<float>(px));
    k.y.push_back(static_cast<float>(py));
    k.z.push_back(static_cast<float>(z));
    k.cx.push_back(static_cast<float>(std::clamp(cx, hw, S.W - hw)));
    k.cy.push_back(static_cast<float>(std::clamp(cy, hh, S.H - hh)));
    k.shape.push_back(shape);
    k.pressed += pressed ? '1' : '0';
  }
  return k;
}

// ------------------------------------------------------------- output

std::string Fmt(const char* f, double v) {
  char b[64];
  snprintf(b, sizeof(b), f, v);
  return b;
}

template <typename T>
std::string Arr(const std::vector<T>& v, const char* f) {
  std::string s = "[";
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) s += ',';
    s += Fmt(f, static_cast<double>(v[i]));
  }
  return s + "]";
}

std::string HtmlAttr(const std::string& s) {
  std::string o;
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '"') o += "&quot;";
    else if (c == '<') o += "&lt;";
    else o += c;
  }
  return o;
}

bool WriteText(const std::wstring& path, const std::string& s) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
  fwrite(s.data(), 1, s.size(), f);
  fclose(f);
  return true;
}

std::wstring FindKairoFrame(const std::wstring& configured) {
  if (!configured.empty() && GetFileAttributesW(configured.c_str()) != INVALID_FILE_ATTRIBUTES) return configured;
  wchar_t buf[MAX_PATH * 2];
  if (SearchPathW(nullptr, L"kairoframe.exe", nullptr, ARRAYSIZE(buf), buf, nullptr)) return buf;
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, ARRAYSIZE(buf));
  if (n && n < ARRAYSIZE(buf)) {
    std::wstring p = std::wstring(buf) + L"\\KairoFrame\\bin\\kairoframe.exe";
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
  }
  return L"";
}

// Runs a command hidden, returns its exit code and combined stdout/stderr.
int RunCapture(const std::wstring& cmd, const std::wstring& cwd, std::string* out) {
  SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si = {sizeof(si)};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = wr;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION pi = {};
  std::wstring mutableCmd = cmd;
  BOOL ok = CreateProcessW(nullptr, &mutableCmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                           cwd.c_str(), &si, &pi);
  CloseHandle(wr);
  if (!ok) {
    CloseHandle(rd);
    return -1;
  }
  char buf[4096];
  DWORD n;
  while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) out->append(buf, n);
  CloseHandle(rd);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return static_cast<int>(code);
}

const char* kArrowSvg =
    "<svg viewBox=\"0 0 12 19\" xmlns=\"http://www.w3.org/2000/svg\">"
    "<path d=\"M0.5 0.5 L0.5 15.5 L4.2 11.8 L6.8 18 L9 17 L6.5 11 L11.5 11 Z\" fill=\"#fff\" stroke=\"#000\" "
    "stroke-width=\"1\" stroke-linejoin=\"round\"/></svg>";

}  // namespace

// ------------------------------------------------------------- options

PolishOptions LoadPolishOptions() {
  PolishOptions o;
  const std::wstring ini = ExeDir() + L"\\screencap.ini";
  static const wchar_t* const kDefaults[][2] = {
      {L"AutoZoom", L"1"},      {L"ZoomLevel", L"2.0"},     {L"IdleMode", L"auto"},
      {L"IdleMinSeconds", L"2"}, {L"IdleSpeed", L"4"},       {L"TrimEnds", L"1"},
      {L"OutputWidth", L"1920"}, {L"CursorScale", L"1.0"},   {L"CursorSmoothMs", L"40"},
      {L"ClickRipple", L"1"},    {L"RenderQuality", L"standard"}, {L"KairoFramePath", L""}};
  for (const auto& kv : kDefaults) {
    wchar_t probe[8];
    GetPrivateProfileStringW(L"polish", kv[0], L"\x01", probe, ARRAYSIZE(probe), ini.c_str());
    if (probe[0] == L'\x01') WritePrivateProfileStringW(L"polish", kv[0], kv[1], ini.c_str());
  }
  wchar_t buf[MAX_PATH * 2];
  auto str = [&](const wchar_t* k) {
    GetPrivateProfileStringW(L"polish", k, L"", buf, ARRAYSIZE(buf), ini.c_str());
    return std::wstring(buf);
  };
  auto num = [&](const wchar_t* k, double def, double lo, double hi) {
    std::wstring v = str(k);
    return v.empty() ? def : std::clamp(wcstod(v.c_str(), nullptr), lo, hi);
  };
  o.autoZoom = num(L"AutoZoom", 1, 0, 1) != 0;
  o.zoom = num(L"ZoomLevel", 2.0, 1.0, 4.0);
  const std::string mode = ToUtf8(str(L"IdleMode"));
  if (mode == "speed" || mode == "cut" || mode == "off" || mode == "auto") o.idleMode = mode;
  o.idleMinSeconds = num(L"IdleMinSeconds", 2, 0.5, 60);
  o.idleSpeed = num(L"IdleSpeed", 4, 1, 10);
  o.trimEnds = num(L"TrimEnds", 1, 0, 1) != 0;
  o.outputWidth = static_cast<int>(num(L"OutputWidth", 1920, 320, 7680));
  o.cursorScale = num(L"CursorScale", 1.0, 0.25, 4);
  o.cursorSmoothMs = num(L"CursorSmoothMs", 40, 0, 500);
  o.clickRipple = num(L"ClickRipple", 1, 0, 1) != 0;
  const std::string q = ToUtf8(str(L"RenderQuality"));
  if (q == "draft" || q == "standard" || q == "high") o.quality = q;
  o.kairoframe = str(L"KairoFramePath");
  return o;
}

std::wstring LatestSession(const std::wstring& dir) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\session_*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return L"";
  std::wstring best;
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && std::wstring(fd.cFileName) > best) best = fd.cFileName;
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return best.empty() ? L"" : dir + L"\\" + best;
}

// --------------------------------------------------------------- polish

PolishResult Polish(const std::wstring& dir, const PolishOptions& o,
                    const std::function<void(const std::wstring&)>& progress) {
  PolishResult r;
  auto say = [&](const std::wstring& s) {
    if (progress) progress(s);
  };
  say(L"读取录制数据…");
  Session S;
  if (!LoadSession(dir, &S, &r.error)) return r;
  for (const VideoFile& v : S.videos) r.sourceSeconds += v.t1 - v.t0;

  const Timeline tl = BuildTimeline(S, o);
  if (tl.pieces.empty() || tl.total < 0.1) {
    r.error = "nothing left to show after trimming";
    return r;
  }
  r.outputSeconds = tl.total;
  r.cuts = tl.cuts;
  r.speedUps = tl.speedUps;
  const std::vector<Shot> shots = BuildShots(S, tl, o);
  r.zoomShots = static_cast<int>(shots.size());

  // Cursor elements: 0 = built-in arrow, then every recorded shape with an image.
  std::vector<std::string> cursorIds;
  std::vector<int> shapeOfCursorId;
  for (size_t i = 0; i < S.shapes.size(); ++i) {
    cursorIds.push_back(S.shapes[i].id);
    shapeOfCursorId.push_back(static_cast<int>(i) + 1);
  }
  const Tracks k = BuildTracks(S, tl, shots, shapeOfCursorId, cursorIds, o);

  // Output size: source aspect, never upscaled, even numbers.
  int ow = std::min(o.outputWidth, static_cast<int>(S.W)) & ~1;
  int oh = static_cast<int>(std::lround(ow * S.H / S.W)) & ~1;
  const double base = ow / S.W;

  say(L"生成 KairoFrame 工程…");
  std::string html;
  html += "<!doctype html>\n<html><head><meta charset=\"utf-8\">\n<title>ScreenCap polish</title>\n<style>\n";
  html += "html,body{margin:0;background:#000}\n";
  // filter:blur(0px) changes nothing visible; it makes KairoFrame hand the footage to the browser frame by frame.
  // Its faster native compositing ("matte") drew some frames of a scaled/panned stage in their initial state
  // (no zoom, cursor at its first position); measured cost of the browser path on a 4K source: about 3%.
  html += "#stage{position:absolute;left:0;top:0;width:" + Fmt("%.0f", S.W) + "px;height:" + Fmt("%.0f", S.H) +
          "px;transform-origin:0 0;overflow:hidden;filter:blur(0px)}\n";
  html += "#stage video{position:absolute;left:0;top:0;width:100%;height:100%}\n";
  html += ".cur{position:absolute;left:0;top:0;transform-origin:0 0;display:none;z-index:10}\n";
  html += ".ring{position:absolute;left:0;top:0;width:" + Fmt("%.0f", 60 * S.dpiScale) + "px;height:" +
          Fmt("%.0f", 60 * S.dpiScale) +
          "px;margin:" + Fmt("%.0f", -30 * S.dpiScale) + "px 0 0 " + Fmt("%.0f", -30 * S.dpiScale) +
          "px;border-radius:50%;border:" + Fmt("%.0f", 4 * S.dpiScale) +
          "px solid rgba(255,255,255,.95);box-shadow:0 0 0 " + Fmt("%.0f", 2 * S.dpiScale) +
          "px rgba(0,0,0,.35);box-sizing:border-box;opacity:0;z-index:9}\n";
  html += "</style></head>\n<body>\n";
  html += "<div id=\"root\" data-composition-id=\"main\" data-start=\"0\" data-width=\"" + std::to_string(ow) +
          "\" data-height=\"" + std::to_string(oh) + "\" data-duration=\"" + Fmt("%.3f", tl.total) +
          "\" data-fps=\"" + Fmt("%.0f", S.fps) + "\" data-no-timeline>\n";
  html += "<div id=\"stage\">\n";
  for (const Piece& p : tl.pieces) {
    const VideoFile& v = S.videos[p.file];
    html += "<video class=\"clip\" muted src=\"" + HtmlAttr(v.file) + "\" data-start=\"" + Fmt("%.3f", p.o0) +
            "\" data-duration=\"" + Fmt("%.3f", p.Len()) + "\" data-media-start=\"" +
            Fmt("%.3f", std::max(0.0, p.s0 - v.t0)) + "\"";
    if (std::fabs(p.rate - 1) > 1e-3) html += " data-playback-rate=\"" + Fmt("%.3f", p.rate) + "\"";
    html += "></video>\n";
  }
  // Cursor elements (sized in source pixels; the stage scale applies on top).
  const double aw = 12 * 1.6 * S.dpiScale, ah = 19 * 1.6 * S.dpiScale;
  html += "<div class=\"cur\" id=\"c0\" style=\"width:" + Fmt("%.1f", aw) + "px;height:" + Fmt("%.1f", ah) +
          "px\">" + kArrowSvg + "</div>\n";
  for (size_t i = 0; i < S.shapes.size(); ++i)
    html += "<img class=\"cur\" id=\"c" + std::to_string(i + 1) + "\" src=\"" + HtmlAttr(S.shapes[i].file) +
            "\" style=\"width:" + Fmt("%.0f", S.shapes[i].w) + "px;height:" + Fmt("%.0f", S.shapes[i].h) + "px\">\n";
  for (int i = 0; i < 4; ++i) html += "<div class=\"ring\" id=\"r" + std::to_string(i) + "\"></div>\n";
  html += "</div>\n";  // stage

  // Sound: only the parts played at normal speed (idle parts are silent by definition).
  int audioClips = 0;
  for (const AudioFile& a : S.audio)
    for (const Piece& p : tl.pieces) {
      if (std::fabs(p.rate - 1) > 1e-3) continue;
      const double s0 = std::max(p.s0, a.t0), s1 = std::min(p.s1, a.t0 + a.dur);
      if (s1 - s0 < 0.05) continue;
      html += "<audio src=\"" + HtmlAttr(a.file) + "\" data-start=\"" + Fmt("%.3f", tl.SrcToOut(s0)) +
              "\" data-media-start=\"" + Fmt("%.3f", s0 - a.t0) + "\" data-duration=\"" + Fmt("%.3f", s1 - s0) +
              "\"></audio>\n";
      ++audioClips;
    }
  html += "</div>\n";  // root

  // Per-frame tracks, computed here so the page only looks values up.
  std::string shapes = "[{\"hx\":" + Fmt("%.2f", 1.6 * S.dpiScale) + ",\"hy\":" + Fmt("%.2f", 1.6 * S.dpiScale) + "}";
  for (const Shape& sh : S.shapes) shapes += ",{\"hx\":" + Fmt("%.0f", sh.hx) + ",\"hy\":" + Fmt("%.0f", sh.hy) + "}";
  shapes += "]";
  std::string clicks = "[";
  for (const Button& b : S.buttons)
    if (b.down && b.onRec && b.button <= 2) {
      if (clicks.size() > 1) clicks += ',';
      clicks += "[" + Fmt("%.3f", tl.SrcToOut(b.t)) + "," + Fmt("%.0f", b.x) + "," + Fmt("%.0f", b.y) + "]";
    }
  clicks += "]";
  html += "<script>\nvar D={fps:" + Fmt("%.0f", S.fps) + ",n:" + std::to_string(k.n) + ",ow:" + std::to_string(ow) +
          ",oh:" + std::to_string(oh) + ",base:" + Fmt("%.6f", base) + ",cscale:" + Fmt("%.3f", o.cursorScale) +
          ",ripple:" + (o.clickRipple ? "1" : "0") + ",\nshapes:" + shapes + ",\nclicks:" + clicks +
          ",\nz:" + Arr(k.z, "%.3f") + ",\ncx:" + Arr(k.cx, "%.1f") + ",\ncy:" + Arr(k.cy, "%.1f") +
          ",\nx:" + Arr(k.x, "%.1f") + ",\ny:" + Arr(k.y, "%.1f") + ",\ns:" + Arr(k.shape, "%.0f") +
          ",\np:\"" + k.pressed + "\"};\n";
  html += R"JS(
(function () {
  var stage = document.getElementById('stage');
  var curs = [], rings = [];
  for (var i = 0; i < D.shapes.length; i++) curs.push(document.getElementById('c' + i));
  for (var r = 0; r < 4; r++) rings.push(document.getElementById('r' + r));
  var shown = -2;
  function seek(t) {
    var i = Math.min(D.n - 1, Math.max(0, Math.round(t * D.fps)));
    var z = D.z[i], s = D.base * z;
    stage.style.transform = 'translate(' + (D.ow / 2 - D.cx[i] * s) + 'px,' + (D.oh / 2 - D.cy[i] * s) + 'px) scale(' + s + ')';
    var sh = D.s[i];
    if (sh !== shown) {
      for (var c = 0; c < curs.length; c++) curs[c].style.display = c === sh ? 'block' : 'none';
      shown = sh;
    }
    if (sh >= 0) {
      var k = D.cscale * (D.p.charAt(i) === '1' ? 0.85 : 1), h = D.shapes[sh];
      curs[sh].style.transform = 'translate(' + (D.x[i] - h.hx * k) + 'px,' + (D.y[i] - h.hy * k) + 'px) scale(' + k + ')';
    }
    var used = 0;
    if (D.ripple) {
      for (var q = D.clicks.length - 1; q >= 0 && used < rings.length; q--) {
        var u = (t - D.clicks[q][0]) / 0.5;
        if (u < 0 || u >= 1) continue;
        var e = rings[used++];
        e.style.opacity = String(1 - u);
        e.style.transform = 'translate(' + D.clicks[q][1] + 'px,' + D.clicks[q][2] + 'px) scale(' + (0.3 + 0.9 * u) + ')';
      }
    }
    for (; used < rings.length; used++) rings[used].style.opacity = '0';
  }
  (window.__mvOnSeek = window.__mvOnSeek || []).push(seek);
  window.addEventListener('hf-seek', function (e) { seek(e.detail.time); });  // Hyperframes; seeking twice is harmless
  seek(0);
})();
)JS";
  html += "</script>\n</body></html>\n";

  r.project = dir + L"\\index.html";
  if (!WriteText(r.project, html)) {
    r.error = "cannot write index.html";
    return r;
  }
  // A small report of the edit, for checking and tweaking.
  std::string rep = JObj()
                        .Num("source_ms", static_cast<int64_t>(r.sourceSeconds * 1000))
                        .Num("output_ms", static_cast<int64_t>(tl.total * 1000))
                        .Num("width", ow)
                        .Num("height", oh)
                        .Num("pieces", static_cast<int64_t>(tl.pieces.size()))
                        .Num("cuts", tl.cuts)
                        .Num("speed_ups", tl.speedUps)
                        .Num("zoom_shots", r.zoomShots)
                        .Num("audio_clips", audioClips)
                        .Num("cursor_shapes", static_cast<int64_t>(S.shapes.size()))
                        .Done();
  WriteText(dir + L"\\polish.json", rep + "\n");

  if (!o.render) {
    r.ok = true;
    return r;
  }
  const std::wstring kf = FindKairoFrame(o.kairoframe);
  if (kf.empty()) {
    r.error = "KairoFrame not found (install it, or set KairoFramePath in [polish] of screencap.ini)";
    return r;
  }
  wchar_t b[64];
  swprintf_s(b, L"KairoFrame 渲染中（%d 帧）…", k.n);
  say(b);
  r.video = dir + L"\\polished.mp4";
  std::string out;
  const std::wstring cmd = L"\"" + kf + L"\" render -o \"" + r.video + L"\" --json --quality " + FromUtf8(o.quality);
  const int code = RunCapture(cmd, dir, &out);
  // The JSON document is the last top-level "{" ... "}" block of the output.
  size_t pos = out.rfind("\n{");
  JVal j;
  const bool parsed = ParseJson(out.substr(pos == std::string::npos ? 0 : pos + 1), &j);
  if (code != 0 || !parsed || !j["ok"].Bool()) {
    r.error = "KairoFrame failed";
    if (parsed && !j["error"].IsNull())
      r.error += ": " + j["error"]["message"].Str() + (j["error"]["hint"].Str().empty() ? "" : " (" + j["error"]["hint"].Str() + ")");
    else if (!out.empty())
      r.error += ": " + out.substr(out.size() > 600 ? out.size() - 600 : 0);
    return r;
  }
  r.renderSeconds = j["seconds"]["total"].Num();
  r.rendered = true;
  r.ok = true;
  return r;
}

}  // namespace sc
