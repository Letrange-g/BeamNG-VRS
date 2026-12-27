// M8.54 triple view: window placement, gaze dead zone, coverage and rotation.
#undef NDEBUG
#include "triple_view.hpp"
#include <cassert>
#include <cmath>
#include <utility>
using namespace beamng_triple;
static bool near(double a, double b, double e = 1e-6) { return std::fabs(a - b) <= e; }
int main() {
 const Tangents full{-1.2, 1.0, 1.1, -1.3};
 // Centred window keeps its share.
 auto w = window(full, 0.4, 0.5, 0, 0);
 assert(near(w.right - w.left, 2.2 * 0.4) && near(w.up - w.down, 2.4 * 0.5));
 assert(near((w.left + w.right) / 2, 0) && near((w.up + w.down) / 2, 0));
 // Gaze at the edge: the window slides back inside.
 w = window(full, 0.4, 0.4, 5, -5);
 assert(near(w.right, full.right) && near(w.down, full.down));
 assert(w.left > full.left && w.up < full.up);
 // Non-finite gaze recentres; share 1 is the full field of view.
 w = window(full, 1, 1, NAN, INFINITY);
 assert(near(w.left, full.left) && near(w.right, full.right) && near(w.up, full.up) && near(w.down, full.down));
 assert(scaledSize(2000, 0.4) == 800 && scaledSize(10, 0.4) == 16);

 // Dead zone: small moves are ignored, a move by either eye moves both.
 GazeFilter g;
 double gx[2]{0.1, 0.12}, gy[2]{0, 0};
 g.update(gx, gy, 3, 0.03, 0);
 assert(g.seeded && near(g.cx[0], 0.1) && near(g.cx[1], 0.12));
 double sx[2]{0.11, 0.13};
 g.update(sx, gy, 3, 0.03, 10);
 assert(near(g.cx[0], 0.1));
 double bx[2]{0.11, 0.2};
 g.update(bx, gy, 3, 0.03, 20);
 assert(near(g.cx[0], 0.11) && near(g.cx[1], 0.2));
 // One eye missing: hold, then recentre after returnMs.
 g.update(bx, gy, 1, 0.03, 300);
 assert(near(g.cx[1], 0.2));
 g.update(bx, gy, 0, 0.03, 600);
 assert(!g.seeded && near(g.cx[0], 0) && near(g.cy[1], 0));

 // M8.61: headsets without eye tracking get a larger, fixed window.
 {
  Settings c;
  auto t = forHeadset(c, true); assert(t.gaze && near(t.sharpWidth, 0.35));
  t = forHeadset(c, false); assert(!t.gaze && near(t.sharpWidth, 0.5) && near(t.sharpHeight, 0.5));
  c.sharpWidth = 0.7; c.fixedHeight = 0.4;
  t = forHeadset(c, false); assert(near(t.sharpWidth, 0.7) && near(t.sharpHeight, 0.4));
  c.gaze = false; assert(!forHeadset(c, true).gaze);
  SilentTracker q;
  assert(!q.widen(false, 100) && !q.widen(false, 15000) && q.widen(false, 15100));
  assert(!q.widen(true, 15200) && !q.widen(false, 90000));
 }
 // Straight ahead: 0 for parallel eyes at any head pose; angled eyes meet at one direction.
 {
  const double d = 3.14159265358979323846 / 180;
  const auto mulq = [](const Quat& a, const Quat& b) { return Quat{a.w*b.x+a.x*b.w+a.y*b.z-a.z*b.y, a.w*b.y-a.x*b.z+a.y*b.w+a.z*b.x,
    a.w*b.z+a.x*b.y-a.y*b.x+a.z*b.w, a.w*b.w-a.x*b.x-a.y*b.y-a.z*b.z}; };
  const Quat head = mulq({0, std::sin(35*d), 0, std::cos(35*d)}, {std::sin(-12*d), 0, 0, std::cos(-12*d)});
  double ax[2], ay[2];
  const Quat same[2]{head, head}; straightAhead(same, ax, ay);
  for(int i = 0; i < 2; ++i) assert(near(ax[i], 0, 1e-9) && near(ay[i], 0, 1e-9));
  const Quat out[2]{mulq(head, {0, std::sin(5*d), 0, std::cos(5*d)}), mulq(head, {0, -std::sin(5*d), 0, std::cos(5*d)})};
  straightAhead(out, ax, ay); // each eye 10 degrees outward: ahead is 10 degrees inward
  assert(near(ax[0], std::tan(10*d), 1e-9) && near(ax[1], -std::tan(10*d), 1e-9) && near(ay[0], 0, 1e-9));
 }
 // Fields of view from narrow to very wide, square and not: the wide views cover each eye.
 for(const Tangents f : {Tangents{-1.0, 0.9, 1.0, -1.0}, Tangents{-1.4, 0.95, 0.96, -1.4}, Tangents{-2.6, 1.0, 1.1, -1.1}, Tangents{-1.1, 1.1, 1.3, -1.2}})
  for(const double aspect : {0.8, 1.0, 1.3}) {
   Settings v; v.middleHeight = 1000; v.middleWidth = uint32_t(1000 * aspect);
   const Tangents both[2]{f, f}; const Quat id[2]{};
   v.middleFov = autoMiddleFov(both, id, id[0], v.middleWidth, v.middleHeight);
   double a = 0, b = 0; middleHalf(v, a, b);
   assert(near(coverage(f, a, b), 1, 1e-9));
  }

 // Coverage of the middle view.
 Settings s; s.middleFov = 90; s.middleWidth = 1000; s.middleHeight = 1000;
 double hx = 0, hy = 0; middleHalf(s, hx, hy);
 assert(near(hx, 1, 1e-9) && near(hy, 1, 1e-9));
 s.middleWidth = 2000; middleHalf(s, hx, hy); // fov is horizontal: the height follows the aspect
 assert(near(hx, 1, 1e-9) && near(hy, 0.5, 1e-9));
 s.middleWidth = 1000; middleHalf(s, hx, hy);
 assert(near(coverage({-1, 1, 1, -1}, hx, hy), 1));
 assert(near(coverage({-2, 2, 1, -1}, hx, hy), 0.5));

 // Auto FOV: two parallel eyes, each -1.4..1.0 wide (mirrored) and +-1 high, at 16:9.
 {
  const Tangents eyes[2]{{-1.4, 1.0, 1.0, -1.0}, {-1.0, 1.4, 1.0, -1.0}};
  const Quat q[2]{};
  const double fov = autoMiddleFov(eyes, q, q[0], 1600, 900, 0);
  // Height needs 1.0 * 16/9 = 1.778 > width's 1.4: the height decides.
  assert(near(std::tan(fov / 2 * 3.14159265358979323846 / 180), 16.0 / 9.0, 1e-6));
  // Square target: the width decides; a 3% margin widens it.
  assert(near(std::tan(autoMiddleFov(eyes, q, q[0], 1000, 1000, 0) / 2 * 3.14159265358979323846 / 180), 1.4, 1e-6));
  assert(near(std::tan(autoMiddleFov(eyes, q, q[0], 1000, 1000) / 2 * 3.14159265358979323846 / 180), 1.4 * 1.03, 1e-6));
 }
 // Same orientation: identity. Eye yawed 90 deg left: its forward (-z) is the middle's -x.
 float rows[3][4]{};
 relativeRotation({}, {}, rows);
 for(int r = 0; r < 3; ++r) for(int c = 0; c < 3; ++c) assert(near(rows[r][c], r == c ? 1 : 0, 1e-6));
 const double h = std::sqrt(0.5);
 relativeRotation({}, {0, h, 0, h}, rows); // +90 deg about y (turn left)
 const double f[3]{0, 0, -1};
 double m[3]{};
 for(int r = 0; r < 3; ++r) m[r] = rows[r][0] * f[0] + rows[r][1] * f[1] + rows[r][2] * f[2];
 assert(near(m[0], -1, 1e-6) && near(m[1], 0, 1e-6) && near(m[2], 0, 1e-6));
 {Settings w; assert(resolveWideSize(w, 5190, 4168)); assert(w.middleWidth >= 1298 && w.middleWidth <= 1330 && w.middleHeight == 1042);}
 {Settings w; w.wideScale = 0.5; resolveWideSize(w, 5190, 4168); assert(w.middleWidth == 2596 && w.middleHeight == 2084);}
 {Settings w; w.wideScale = 0.1; resolveWideSize(w, 1000, 900); assert(w.middleWidth == 256 && w.middleHeight == 256);}
 {Settings w; w.middleWidth = 1280; w.middleHeight = 880; resolveWideSize(w, 5190, 4168); assert(w.middleWidth == 1280 && w.middleHeight == 880);}
 {Settings w; w.sharpWidth = 0.25; w.sharpHeight = 0.25; assert(resolveWideSize(w, 5190, 4168));
  assert(w.middleWidth != 1298 && !wideSizeClashes(w.middleWidth, w.middleHeight, 1298, 1042));}
 // Larger than the focus view: nothing the game makes for it can match, so it stays as asked.
 {Settings w; w.wideScale = 0.40; assert(!resolveWideSize(w, 4360, 4360)); assert(w.middleWidth == 1744 && w.middleHeight == 1744);}
 // Fixed focus view, DLSS at 80 %: 2180 * 0.8 = 1744, the wide size asked for. No upscaling
 // setting may give the wide size, whatever the headset's shape.
 for(const auto& [fw, fh] : {std::pair<uint32_t, uint32_t>{4360, 4360}, {5190, 4168}, {3096, 3312}, {2064, 2208}, {4312, 5104}})
  for(const double focus : {0.35, 0.5, 0.7}) for(const double share : {0.25, 0.4, 0.5}) {
   Settings w; w.sharpWidth = w.sharpHeight = focus; w.wideScale = share; resolveWideSize(w, fw, fh);
   const uint32_t iw = scaledSize(fw, focus), ih = scaledSize(fh, focus);
   for(int k = 100; k <= 1000; ++k) {
    const long cw = std::lround(iw * k / 1000.0), ch = std::lround(ih * k / 1000.0);
    assert(!(cw == long(w.middleWidth) && (ch == long(w.middleHeight) || ch == long(w.middleHeight) + 2)));
   }
  }
 {Settings w; w.sharpWidth = 0.5; w.sharpHeight = 0.5; resolveWideSize(w, 5190, 4168); // 2595x2084 at half: 1297.5x1042
  assert(!wideSizeClashes(w.middleWidth, w.middleHeight, 2595, 2084));}
 {Settings w; resolveWideSize(w, 0, 0); assert(w.middleWidth == 1280 && w.middleHeight == 880);}
 // M8.58 [Scissor] in quad views (defaults: top/bottom 0.30, outer edges 0.10, nose 0).
 {const Cut cut[2]{{0.30, 0.30, 0.10, 0}, {0.30, 0.30, 0, 0.10}};
  double kw = 0, kh = 0; wideKeep(cut, kw, kh);
  assert(near(kw, 1.0, 1e-9) && near(kh, 0.40, 1e-9)); // symmetric frusta: only top/bottom shrink them
  Settings w; resolveWideSize(w, 5190, 4168, kw, kh);
  assert(w.middleWidth == 1298 && w.middleHeight == 416);
  const Tangents f{-1.2, 0.8, 1.0, -1.0};
  const Tangents k = cutTangents(f, cut[0]);
  assert(near(k.left, -1.0, 1e-9) && near(k.right, 0.8, 1e-9) && near(k.up, 0.4, 1e-9) && near(k.down, -0.4, 1e-9));
  // The focus keeps its angle: 0.35 of the full height is 0.875 of the kept 0.40.
  assert(near(keptShare(0.35, 0.40), 0.875, 1e-9) && near(keptShare(0.5, 0.40), 1.0, 1e-9));
  const Tangents win = window(k, keptShare(0.35, 0.9), keptShare(0.35, 0.40), 0, 0.9); // gaze high up
  assert(near(win.up - win.down, 0.35 * 2.0, 1e-9) && win.up <= k.up + 1e-9 && win.down >= k.down - 1e-9);}
 {const Cut none[2]{}; double kw = 0, kh = 0; wideKeep(none, kw, kh); assert(kw == 1 && kh == 1);}
 return 0;
}
