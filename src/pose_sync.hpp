#pragma once

// M8.59 quad views: which head pose the game's camera script really used.
//
// The wide views are placed by Lua from the head pose the game hands its camera script;
// the eyes are placed by the engine from xrLocateViews. M8.57 moved the eyes to the pose
// it assumed the script had used (a rule based on display times). This class replaces the
// assumption: the script reports the pose the moment it gets it (Tracker::mark), and the
// tracker finds which xrLocateSpace result that was.
//
// The game may recentre and converts to its own axes, so poses are not compared directly.
// The angle between two orientations survives both, so for each candidate ("the j-th newest
// distinct sample when the script ran") the head turn since a reference moment is compared
// with the turn the script saw. The right candidate gives ~0 whenever the head has moved.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include "triple_view.hpp"

namespace beamng_sync {

using Quat = beamng_triple::Quat;

struct Sample {
 uint64_t space = 0, base = 0; // XrSpace handles
 int64_t time = 0;             // display time it was located for
 Quat q{};
 double p[3]{};
 bool valid = false;
};

// Angle between two orientations in degrees; accurate for tiny angles (no acos near 1).
inline double angleDeg(const Quat& a, const Quat& b) {
 const double na = std::sqrt(a.x*a.x + a.y*a.y + a.z*a.z + a.w*a.w), nb = std::sqrt(b.x*b.x + b.y*b.y + b.z*b.z + b.w*b.w);
 if(!(na > 0) || !(nb > 0)) return 0;
 const double s = (a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w) < 0 ? -1 : 1;
 const double dx = a.x/na - s*b.x/nb, dy = a.y/na - s*b.y/nb, dz = a.z/na - s*b.z/nb, dw = a.w/na - s*b.w/nb;
 return 4 * std::asin(std::min(1.0, std::sqrt(dx*dx + dy*dy + dz*dz + dw*dw) / 2)) * 180.0 / 3.14159265358979323846;
}

class Tracker {
public:
 static constexpr int candidates = 4;
 // Every xrLocateSpace result of a VIEW space, in call order. Repeats are dropped.
 void sample(const Sample& s) {
  const Sample& last = ring_[(count_ + ringSize - 1) % ringSize];
  if(count_ && last.time == s.time && last.base == s.base && last.p[0] == s.p[0] && last.p[1] == s.p[1] && last.p[2] == s.p[2] &&
     last.q.x == s.q.x && last.q.y == s.q.y && last.q.z == s.q.z && last.q.w == s.q.w) return;
  ring_[count_ % ringSize] = s;
  ring_[count_ % ringSize].valid = true;
  ++count_;
 }
 // The camera script just received head orientation `lua`.
 void mark(const Quat& lua) {
  Mark m{};
  m.lua = lua;
  for(int j = 0; j < candidates; ++j)
   if(count_ > uint64_t(j)) m.cand[j] = ring_[(count_ - 1 - j) % ringSize];
  calibrate(m);
  latest_ = m;
  ++marks_;
 }
 // The head pose of the newest mark; false before the first one.
 bool head(Sample& out) const {
  if(!marks_ || !latest_.cand[choice_].valid) return false;
  out = latest_.cand[choice_];
  return true;
 }
 uint64_t marks() const { return marks_; }
 int choice() const { return choice_; }
 double error(int j) const { return error_[size_t(j)]; }
 uint32_t moving() const { return moving_; }
 void reset() { *this = Tracker{}; }

private:
 static constexpr uint64_t ringSize = 16;
 struct Mark { Quat lua{}; std::array<Sample, candidates> cand{}; };
 void calibrate(const Mark& m) {
  if(!m.cand[candidates - 1].valid) return;
  if(!haveRef_ || ++sinceRef_ > 90) { ref_ = m; haveRef_ = true; sinceRef_ = 0; return; }
  const double turned = angleDeg(m.lua, ref_.lua);
  std::array<double, candidates> e{};
  double least = 1e9;
  for(int j = 0; j < candidates; ++j) {
   e[size_t(j)] = std::fabs(turned - angleDeg(m.cand[size_t(j)].q, ref_.cand[size_t(j)].q));
   least = std::min(least, e[size_t(j)]);
  }
  // A recentre (or a space change) moves everything at once: start from a new reference.
  if(least > 1.0) { ref_ = m; sinceRef_ = 0; return; }
  // Only frames in which the candidates differ can tell them apart.
  const auto [lo, hi] = std::minmax_element(e.begin(), e.end());
  if(*hi - *lo < 0.02) return;
  ++moving_;
  const double k = moving_ < 20 ? 1.0 / moving_ : 0.05;
  for(int j = 0; j < candidates; ++j) error_[size_t(j)] += (e[size_t(j)] - error_[size_t(j)]) * k;
  if(moving_ < 20) return;
  const int best = int(std::min_element(error_.begin(), error_.end()) - error_.begin());
  if(best != choice_ && error_[size_t(best)] < 0.6 * error_[size_t(choice_)]) choice_ = best;
 }
 std::array<Sample, ringSize> ring_{};
 uint64_t count_ = 0, marks_ = 0;
 Mark latest_{}, ref_{};
 bool haveRef_ = false;
 uint32_t sinceRef_ = 0, moving_ = 0;
 std::array<double, candidates> error_{};
 int choice_ = 0;
};

// HalfRate: each wide view is drawn every other frame, the eyes taking turns, and the
// composition turns the older one to the current head pose. auto: only while the GPU is
// short of time, with a gap between the two limits and a minimum stay so it cannot flap.
enum class HalfRate { off, on, automatic };
struct HalfRateControl {
 HalfRate mode = HalfRate::off;
 bool active = false;
 uint64_t sinceMs = 0;
 bool update(double gpuMs, double budgetMs, uint64_t nowMs) {
  if(mode != HalfRate::automatic) { active = mode == HalfRate::on; return active; }
  if(gpuMs <= 0 || budgetMs <= 0 || (sinceMs && nowMs - sinceMs < 3000)) return active;
  const double load = gpuMs / budgetMs;
  const bool want = active ? load > 0.60 : load > 0.82;
  if(want != active || !sinceMs) { active = want; sinceMs = nowMs; }
  return active;
 }
};
// Which wide views to draw in script frame n: bit 0 left, bit 1 right.
inline uint32_t wideMask(bool halfRate, uint64_t n) { return halfRate ? (n & 1 ? 2u : 1u) : 3u; }

} // namespace beamng_sync
