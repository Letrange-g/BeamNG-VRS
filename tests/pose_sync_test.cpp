#include "pose_sync.hpp"
#include <cassert>
#include <cmath>
using namespace beamng_sync;
static Quat yaw(double deg) { const double a = deg * 3.14159265358979323846 / 360; return {0, std::sin(a), 0, std::cos(a)}; }
static Quat mul(const Quat& a, const Quat& b) {
 return {a.w*b.x+a.x*b.w+a.y*b.z-a.z*b.y, a.w*b.y-a.x*b.z+a.y*b.w+a.z*b.x, a.w*b.z+a.x*b.y-a.y*b.x+a.z*b.w, a.w*b.w-a.x*b.x-a.y*b.y-a.z*b.z};
}
// The game's own axes (x, -z, y), conjugated, after a recentre by `c`.
static Quat game(const Quat& c, const Quat& q) { const Quat r = mul(c, q); return {-r.x, r.z, -r.y, r.w}; }
static double headAt(double t) { return 25 * std::sin(t * 2.1) + 6 * std::sin(t * 5.3); }

// Two samples per frame, the script reading the one `back` samples before the newest.
static void run(int back, bool recentre) {
 Tracker k; Quat c = yaw(37);
 std::array<Quat, 8> recent{};
 double worst = 0;
 for(int f = 0; f < 600; ++f) {
  for(int s = 0; s < 2; ++s) {
   const Quat q = yaw(headAt((f + s * 0.75) / 75.0));
   for(size_t i = 7; i > 0; --i) recent[i] = recent[i - 1];
   recent[0] = q;
   k.sample({1, 2, f, q, {0, 0, 0}, false});
   k.sample({1, 2, f, q, {0, 0, 0}, false}); // repeated call: dropped
  }
  if(recentre && f == 300) c = yaw(-80);
  k.mark(game(c, recent[size_t(back)]));
  Sample h; assert(k.head(h) || f < 2);
  if(f > 150) worst = std::max(worst, angleDeg(h.q, recent[size_t(back)]));
 }
 assert(k.choice() == back);
 assert(worst < 1e-6);
}
int main() {
 assert(std::fabs(angleDeg(yaw(10), yaw(10.01)) - 0.01) < 1e-9);
 const Quat n = yaw(20); assert(angleDeg(n, {-n.x, -n.y, -n.z, -n.w}) < 1e-9);
 {Tracker k; Sample s; assert(!k.head(s)); k.mark(yaw(0)); assert(!k.head(s));}
 for(int back = 0; back < Tracker::candidates; ++back) { run(back, false); run(back, true); }
 // A still head never moves the choice.
 {Tracker k; for(int f = 0; f < 300; ++f) { k.sample({1, 2, f, yaw(5), {}, false}); k.mark(yaw(5)); } assert(k.choice() == 0 && k.moving() == 0);}
 HalfRateControl h;
 assert(!h.update(20, 13.3, 1)); h.mode = HalfRate::on; assert(h.update(1, 13.3, 1));
 h = {}; h.mode = HalfRate::automatic;
 assert(!h.update(9, 13.3, 1000)); assert(!h.update(13, 13.3, 2000)); // minimum stay
 assert(h.update(12, 13.3, 5000)); assert(h.update(9, 13.3, 9000)); assert(!h.update(7, 13.3, 13000));
 assert(wideMask(false, 1) == 3 && wideMask(true, 0) == 1 && wideMask(true, 1) == 2);
 return 0;
}
