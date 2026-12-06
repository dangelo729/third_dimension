// SPDX-License-Identifier: MIT
// near suite: faces that cross the camera's near plane, drawn clipped at it.
// a 160x120 target logs every pixel a span fills and every pixel a line
// plots; the camera sits at the origin looking down +z (view space is world
// space), so what should be covered is worked out ray by ray: a ground
// strip, a narrow road, a concave U and a box, each reaching behind the eye,
// draw their part in front of the plane and nothing behind it, in every
// mode; their lines stop where the plane cuts them; the outline depth test
// still hides what is under a cut face; the facing of a cut face is its own
// (a box looked into from its cut-open end draws nothing, and turned inside
// out covers the screen without a crack); the counts say what was cut and
// what skipped; a cut face's triangles in front draw exactly as the draw
// loop draws a whole face's; and a fuzz of scenes around the eye stays in
// bounds and deterministic. draws no shared fuzz.

#include <cmath>
#include <cstring>
#include <initializer_list>

#include "TD_Primitives.h"
#include "TD_Scene.h"

#include "test_common.h"

namespace {

const int NW = 160, NH = 120;
const float F = 100.0f, CX = NW * 0.5f, CY = NH * 0.5f;

// every pixel a span filled and a line plotted, and what the frame shows:
// the last shade written, -1 where none was.
struct NearLog : TD_RenderTarget {
  uint8_t fill[NH][NW], ink[NH][NW];
  float last[NH][NW];
  long oob = 0;
  void clear() {
    std::memset(fill, 0, sizeof fill);
    std::memset(ink, 0, sizeof ink);
    for (int y = 0; y < NH; ++y)
      for (int x = 0; x < NW; ++x) last[y][x] = -1.0f;
    oob = 0;
  }
  int16_t width() override { return NW; }
  int16_t height() override { return NH; }
  void plotShade(int16_t x, int16_t y, float s) override {
    if (x < 0 || y < 0 || x >= NW || y >= NH) {
      ++oob;
      return;
    }
    ink[y][x] = 1;
    last[y][x] = s;
  }
  void plotShadeSpan(int16_t y, int16_t xs, int16_t xe, float l, float s, float sl) override {
    if (y < 0 || y >= NH || xs < 0 || xe >= NW || xe < xs) {
      ++oob;
      return;
    }
    for (int x = xs; x <= xe; ++x) {
      fill[y][x] = 1;
      last[y][x] = s + (x + 0.5f - l) * sl;
    }
  }
  long count(const uint8_t (*a)[NW]) const {
    long n = 0;
    for (int y = 0; y < NH; ++y)
      for (int x = 0; x < NW; ++x) n += a[y][x] != 0;
    return n;
  }
  // the same frame shown: every pixel's last shade, bit for bit
  bool same(const NearLog &o) const { return std::memcmp(last, o.last, sizeof last) == 0; }
};

// every span and line pixel in order, its floats bit for bit: two frames
// agree on a run of calls only if the renderer made exactly those calls.
struct SpanLog : TD_RenderTarget {
  static const int CAP = 4096;
  float rec[CAP][6];
  int n = 0;
  int16_t width() override { return NW; }
  int16_t height() override { return NH; }
  void plotShade(int16_t x, int16_t y, float s) override {
    if (n < CAP) {
      float r[6] = {-1.0f, (float)x, (float)y, s, 0.0f, 0.0f};
      std::memcpy(rec[n++], r, sizeof r);
    }
  }
  void plotShadeSpan(int16_t y, int16_t xs, int16_t xe, float l, float s, float sl) override {
    if (n < CAP) {
      float r[6] = {(float)y, (float)xs, (float)xe, l, s, sl};
      std::memcpy(rec[n++], r, sizeof r);
    }
  }
};

void eyeAtOrigin(TD_Camera &cam, float nearZ) {
  cam.lookAt({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
  cam.setFocalPixels(F);
  cam.setCenterPixels(CX, CY);
  cam.setNearSkip(nearZ);
}

// a level quad at height y over x0..x1, z0..z1, one face of two triangles,
// facing up (or down).
struct Level {
  float v[4][3];
  uint16_t t[2][3];
  float n[6][3];
  uint16_t f[1][4] = {{0, 2, 0, 4}};
  uint16_t l[4];
  TD_Mesh m;
  Level(float x0, float x1, float y, float z0, float z1, bool up) {
    const float vv[4][3] = {{x0, y, z0}, {x1, y, z0}, {x1, y, z1}, {x0, y, z1}};
    std::memcpy(v, vv, sizeof v);
    const uint16_t upT[2][3] = {{0, 3, 2}, {0, 2, 1}}, downT[2][3] = {{0, 1, 2}, {0, 2, 3}};
    const uint16_t upL[4] = {0, 3, 2, 1}, downL[4] = {0, 1, 2, 3};
    std::memcpy(t, up ? upT : downT, sizeof t);
    std::memcpy(l, up ? upL : downL, sizeof l);
    for (int k = 0; k < 6; ++k) {
      n[k][0] = 0.0f;
      n[k][1] = up ? 1.0f : -1.0f;
      n[k][2] = 0.0f;
    }
    m = {v, t, n, f, l, nullptr, 4, 2, 1, 4, 12.0f};
  }
};

// a U lying at height y, open toward +z: a base over |x| <= 0.3, z -1..2,
// and two arms over 0.1 <= |x| <= 0.3, z 2..6; one concave face of six
// ear-clipped triangles, facing up.
struct LevelU {
  float v[8][3];
  uint16_t t[6][3] = {{0, 7, 6}, {0, 6, 5}, {0, 5, 4}, {0, 4, 1}, {1, 4, 3}, {1, 3, 2}};
  float n[18][3];
  uint16_t f[1][4] = {{0, 6, 0, 8}};
  uint16_t l[8] = {0, 7, 6, 5, 4, 3, 2, 1};
  TD_Mesh m;
  explicit LevelU(float y) {
    const float xz[8][2] = {{-0.3f, -1.0f}, {0.3f, -1.0f}, {0.3f, 6.0f},  {0.1f, 6.0f},
                            {0.1f, 2.0f},   {-0.1f, 2.0f}, {-0.1f, 6.0f}, {-0.3f, 6.0f}};
    for (int k = 0; k < 8; ++k) {
      v[k][0] = xz[k][0];
      v[k][1] = y;
      v[k][2] = xz[k][1];
    }
    for (int k = 0; k < 18; ++k) {
      n[k][0] = 0.0f;
      n[k][1] = 1.0f;
      n[k][2] = 0.0f;
    }
    m = {v, t, n, f, l, nullptr, 8, 6, 1, 8, 7.0f};
  }
  static bool inside(double x, double z) {
    if (z >= -1.0 && z <= 2.0) return std::fabs(x) <= 0.3;
    if (z > 2.0 && z <= 6.0) return std::fabs(x) <= 0.3 && std::fabs(x) >= 0.1;
    return false;
  }
};

// where the ray through screen point (u, v) meets the level y < 0: its x
// and z, false when it never does (at or above the horizon).
bool groundHit(double u, double v, double y, double &x, double &z) {
  const double dv = v - CY;
  if (dv <= 0.0) return false;
  z = -y * F / dv;
  x = (u - CX) * z / F;
  return true;
}

// pixels whose cover is certain, every sample at +-1 px agreeing, compared
// with a frame's fill: the ones it got wrong, and the ones covered.
template <typename Covered>
void coverAudit(const NearLog &log, Covered covered, long &wrong, long &covers) {
  wrong = covers = 0;
  for (int py = 0; py < NH; ++py)
    for (int px = 0; px < NW; ++px) {
      const double u = px + 0.5, v = py + 0.5;
      const bool c = covered(u, v);
      bool certain = true;
      for (int dy = -1; dy <= 1 && certain; ++dy)
        for (int dx = -1; dx <= 1 && certain; ++dx) certain = covered(u + dx, v + dy) == c;
      if (!certain) continue;
      covers += c;
      wrong += c != (log.fill[py][px] != 0);
    }
}

bool renderLog(TD_Scene &scene, NearLog &log, TD_RenderMode mode, bool depthTest) {
  log.clear();
  scene.setRenderMode(mode);
  scene.setOutlineDepthTest(depthTest);
  return scene.render(log);
}

void composeLog(TD_Renderer &r, NearLog &log, std::initializer_list<TD_Scene *> passes) {
  log.clear();
  r.setMode(TD_OUTLINE);
  r.setOutlineDepthTest(true);
  CHECK(log.beginFrame(), "near compose: beginFrame failed");
  r.clearOutlineDepth();
  for (TD_Scene *s : passes)
    CHECK(r.renderPass(*s, s->camera, log), "near compose: pass failed (status %d)",
          (int)r.lastStatus());
  log.endFrame();
}

const char *modeName(int m) {
  static const char *names[] = {"shaded", "solid", "wireframe", "cel", "outline", "outline+dt"};
  return names[m];
}

}  // namespace

void runNearTests() {
  static NearLog log, base;
  const long oob0 = oobCount;

  // ---- N1. a ground strip reaching behind the eye ----
  // the level y = -0.2 over |x| <= 3, z -2..10, with the plane at 0.5: it is
  // cut at z = 0.5, row 100. the fill is the strip's ray-cast cover, rows
  // 62 to 100, and nothing under row 101; it is one face, drawn, not
  // skipped. every mode, the outline with and without its depth test.
  {
    Level strip(-3.0f, 3.0f, -0.2f, -2.0f, 10.0f, true);
    CHECK(td_validateMesh(strip.m), "N1: strip mesh must validate");
    TD_Scene scene;
    TD_Object obj(strip.m);
    scene.add(obj);
    eyeAtOrigin(scene.camera, 0.5f);
    scene.light.setDirection(0.3f, 0.8f);
    auto covered = [](double u, double v) {
      double x, z;
      return groundHit(u, v, -0.2, x, z) && z >= 0.5 && z <= 10.0 && std::fabs(x) <= 3.0;
    };
    for (int m = 0; m < 6; ++m) {
      const TD_RenderMode mode = m == 5 ? TD_OUTLINE : (TD_RenderMode)m;
      CHECK(renderLog(scene, log, mode, m == 5), "N1 %s: render failed", modeName(m));
      CHECK(scene.renderer().lastDrawCount() == 1 && scene.renderer().lastNearSkipCount() == 0,
            "N1 %s: the strip must draw cut, not skipped (%u drawn, %u skipped)", modeName(m),
            scene.renderer().lastDrawCount(), scene.renderer().lastNearSkipCount());
      long below = 0;
      for (int y = 102; y < NH; ++y)
        for (int x = 0; x < NW; ++x) below += log.fill[y][x] + log.ink[y][x];
      CHECK(below == 0, "N1 %s: %ld px drawn past the near plane's row", modeName(m), below);
      CHECK(log.oob == 0, "N1 %s: %ld px out of bounds", modeName(m), log.oob);
      if (mode == TD_WIREFRAME) {
        CHECK(log.count(log.ink) > 40, "N1 wireframe: the strip's far edge must draw");
        continue;
      }
      long wrong, covers;
      coverAudit(log, covered, wrong, covers);
      CHECK(covers > 3000, "N1 %s: premise: %ld certain covered px", modeName(m), covers);
      CHECK(wrong == 0, "N1 %s: %ld certain px filled wrong", modeName(m), wrong);
    }
  }

  // ---- N2. a road's lines stop at the plane ----
  // the same level, |x| <= 0.25: its two sides run from the far edge (row
  // 62) down to where the plane cuts them, row 100, x 30 and 130, on
  // screen. they ink to that row and stop: inked to within a pixel of it,
  // nothing past it; its far edge inks, its near edge (behind the eye) does
  // not. with the fill, a fill-less road, and under the depth test.
  {
    Level road(-0.25f, 0.25f, -0.2f, -2.0f, 10.0f, true);
    TD_Scene scene;
    TD_Object obj(road.m);
    scene.add(obj);
    eyeAtOrigin(scene.camera, 0.5f);
    for (int k = 0; k < 6; ++k) {
      const bool fill = k < 3, dt = k % 3 == 2;
      const TD_RenderMode mode = k % 3 == 0 ? TD_SOLID : TD_OUTLINE;
      obj.setFill(fill);
      CHECK(renderLog(scene, log, mode, dt), "N2.%d: render failed", k);
      int lowest = -1;
      long past = 0, sides = 0;
      for (int y = 0; y < NH; ++y)
        for (int x = 0; x < NW; ++x) {
          if (!log.ink[y][x]) continue;
          if (y > lowest) lowest = y;
          past += y > 100;
          // each side's line: x = 80 +- 1.25 (y + 0.5 - 60)
          const double off = std::fabs(std::fabs(x + 0.5 - CX) - 1.25 * (y + 0.5 - CY));
          sides += y >= 70 && off <= 1.5;
        }
      CHECK(lowest >= 99 && lowest <= 100, "N2.%d: the sides must ink down to row 100 (lowest %d)",
            k, lowest);
      CHECK(past == 0, "N2.%d: %ld ink px past the plane's row", k, past);
      CHECK(sides >= 2 * 28, "N2.%d: the sides must ink their length (%ld px)", k, sides);
      long farEdge = 0;
      for (int x = 76; x <= 84; ++x) farEdge += log.ink[62][x] || log.ink[61][x];
      CHECK(farEdge >= 5, "N2.%d: the far edge must ink (%ld px)", k, farEdge);
    }
    obj.setFill(true);
  }

  // ---- N3. a concave face cut by the plane ----
  // a U of six ear-clipped triangles at y = -0.2, its base from z = -1 (behind
  // the eye) to 2, its arms to 6, the plane at 0.4 (row 110). the fill is
  // its ray-cast cover, the notch between the arms left open.
  {
    LevelU u(-0.2f);
    CHECK(td_validateMesh(u.m), "N3: U mesh must validate");
    for (int k = 0; k < 6; ++k) {
      const float *a = u.v[u.t[k][0]], *b = u.v[u.t[k][1]], *c = u.v[u.t[k][2]];
      const float cy = (b[2] - a[2]) * (c[0] - a[0]) - (b[0] - a[0]) * (c[2] - a[2]);
      CHECK(cy > 0.0f, "N3: premise: triangle %d faces up", k);
    }
    TD_Scene scene;
    TD_Object obj(u.m);
    scene.add(obj);
    eyeAtOrigin(scene.camera, 0.4f);
    auto covered = [](double uu, double v) {
      double x, z;
      return groundHit(uu, v, -0.2, x, z) && z >= 0.4 && LevelU::inside(x, z);
    };
    for (int m = 0; m < 6; ++m) {
      if (m == TD_WIREFRAME) continue;
      const TD_RenderMode mode = m == 5 ? TD_OUTLINE : (TD_RenderMode)m;
      CHECK(renderLog(scene, log, mode, m == 5), "N3 %s: render failed", modeName(m));
      long wrong, covers;
      coverAudit(log, covered, wrong, covers);
      CHECK(covers > 2000, "N3 %s: premise: %ld certain covered px", modeName(m), covers);
      CHECK(wrong == 0, "N3 %s: %ld certain px filled wrong", modeName(m), wrong);
      long notch = 0;  // between the arms, z 3..5: x 0 on screen, rows 64..66
      for (int y = 64; y <= 66; ++y) notch += log.fill[y][79] + log.fill[y][80];
      CHECK(notch == 0, "N3 %s: the notch must stay open (%ld px)", modeName(m), notch);
    }
  }

  // ---- N4. the depth test hides what is under a cut face ----
  // the N1 strip, and a box under it (top at y = -0.3, z 2.8..3.2), every
  // ray to which crosses the strip first: under the outline depth test the
  // frame is the strip's alone, the box in the same pass or in a pass
  // before or after it. a box between the eye and the strip (y -0.17 to
  // -0.07, z 1.45..1.55) shows.
  {
    Level strip(-3.0f, 3.0f, -0.2f, -2.0f, 10.0f, true);
    TD_BoxMesh boxMesh(0.4f, 0.4f, 0.4f);
    TD_Scene scene, under, over;
    TD_Object s0(strip.m), b0(boxMesh), b1(boxMesh), b2(boxMesh);
    scene.add(s0);
    under.add(b1);
    eyeAtOrigin(scene.camera, 0.5f);
    eyeAtOrigin(under.camera, 0.5f);
    eyeAtOrigin(over.camera, 0.5f);
    b0.setPosition(0.0f, -0.5f, 3.0f);
    b1.setPosition(0.0f, -0.5f, 3.0f);
    b2.setPosition(0.0f, -0.12f, 1.5f);
    b2.setScale(0.25f);
    over.add(b2);
    CHECK(renderLog(scene, base, TD_OUTLINE, true), "N4: strip render failed");
    CHECK(base.count(base.fill) > 3000, "N4: premise: the strip fills");
    scene.add(b0);
    CHECK(renderLog(scene, log, TD_OUTLINE, true), "N4: strip + box render failed");
    CHECK(log.same(base), "N4: a box under the cut strip must not show, in one pass");
    CHECK(renderLog(under, log, TD_OUTLINE, true) && log.count(log.fill) > 100,
          "N4: premise: the box alone draws");
    scene.remove(b0);
    composeLog(scene.renderer(), log, {&scene, &under});
    CHECK(log.same(base), "N4: a box under the cut strip must not show, in a later pass");
    composeLog(scene.renderer(), log, {&under, &scene});
    CHECK(log.same(base), "N4: a box under the cut strip must not show, in an earlier pass");
    composeLog(scene.renderer(), log, {&scene, &over});
    CHECK(!log.same(base), "N4: a box over the cut strip must show");
  }

  // ---- N5. what is cut and what is skipped ----
  // a level wholly behind the plane draws nothing and is counted skipped;
  // the N1 strip with the near distance at 0 or below (no plane to clip at)
  // is skipped whole, as it always was.
  {
    Level behind(-3.0f, 3.0f, -0.2f, -2.0f, 0.3f, true);
    Level strip(-3.0f, 3.0f, -0.2f, -2.0f, 10.0f, true);
    TD_Scene a, b;
    TD_Object oa(behind.m), ob(strip.m);
    a.add(oa);
    b.add(ob);
    eyeAtOrigin(a.camera, 0.5f);
    for (int m = 0; m < 6; ++m) {
      const TD_RenderMode mode = m == 5 ? TD_OUTLINE : (TD_RenderMode)m;
      CHECK(renderLog(a, log, mode, m == 5), "N5 %s: render failed", modeName(m));
      CHECK(log.count(log.fill) + log.count(log.ink) == 0,
            "N5 %s: a face wholly behind the plane must draw nothing", modeName(m));
      CHECK(a.renderer().lastNearSkipCount() == 1 && a.renderer().lastDrawCount() == 0,
            "N5 %s: a face wholly behind is skipped (%u skipped, %u drawn)", modeName(m),
            a.renderer().lastNearSkipCount(), a.renderer().lastDrawCount());
    }
    const float noPlane[2] = {0.0f, -0.5f};
    for (int k = 0; k < 2; ++k) {
      eyeAtOrigin(b.camera, noPlane[k]);
      CHECK(renderLog(b, log, TD_SOLID, false), "N5: render failed at near %g", noPlane[k]);
      CHECK(log.count(log.fill) + log.count(log.ink) == 0 && b.renderer().lastNearSkipCount() == 1,
            "N5: with no plane to clip at (near %g) the strip is skipped whole", noPlane[k]);
    }
  }

  // ---- N6. a cut face's facing is its own ----
  // a level seen from below is a back face, culled in every mode; seen from
  // above, drawn. a box cut
  // open at its near end (z 0.1..1.1, the plane at 0.3) is looked into:
  // every face left is a back face, so nothing draws; turned inside out
  // (cull sign -1) its inside covers every pixel of the screen, the cut
  // walls meeting without a crack.
  {
    Level up(-3.0f, 3.0f, 0.2f, -2.0f, 10.0f, true), down(-3.0f, 3.0f, 0.2f, -2.0f, 10.0f, false);
    TD_Scene su, sd;
    TD_Object ou(up.m), od(down.m);
    su.add(ou);
    sd.add(od);
    eyeAtOrigin(su.camera, 0.5f);
    eyeAtOrigin(sd.camera, 0.5f);
    for (int m = 0; m < 6; ++m) {
      const TD_RenderMode mode = m == 5 ? TD_OUTLINE : (TD_RenderMode)m;
      CHECK(renderLog(su, log, mode, m == 5), "N6 %s: render failed", modeName(m));
      CHECK(log.count(log.fill) + log.count(log.ink) == 0 && su.renderer().lastDrawCount() == 0,
            "N6 %s: a cut level seen from below must be culled", modeName(m));
      CHECK(renderLog(sd, log, mode, m == 5), "N6 %s: render failed", modeName(m));
      CHECK(sd.renderer().lastDrawCount() == 1 && log.count(log.fill) + log.count(log.ink) > 40,
            "N6 %s: a cut level facing the eye must draw", modeName(m));
    }

    TD_BoxMesh boxMesh;
    TD_Scene s;
    TD_Object box(boxMesh);
    s.add(box);
    box.setPosition(0.0f, 0.0f, 0.6f);
    eyeAtOrigin(s.camera, 0.3f);
    for (int m = 0; m < 6; ++m) {
      const TD_RenderMode mode = m == 5 ? TD_OUTLINE : (TD_RenderMode)m;
      s.renderer().setCullSign(1.0f);
      CHECK(renderLog(s, log, mode, m == 5), "N6 box %s: render failed", modeName(m));
      CHECK(log.count(log.fill) + log.count(log.ink) == 0 && s.renderer().lastDrawCount() == 0,
            "N6 box %s: looked into, the cut-open box must draw nothing (%ld px, %u faces)",
            modeName(m), log.count(log.fill) + log.count(log.ink), s.renderer().lastDrawCount());
      CHECK(s.renderer().lastNearSkipCount() == 1, "N6 box %s: its near end is skipped",
            modeName(m));
      if (mode == TD_WIREFRAME) continue;
      s.renderer().setCullSign(-1.0f);
      CHECK(renderLog(s, log, mode, m == 5), "N6 box %s: render failed", modeName(m));
      CHECK(log.count(log.fill) == (long)NW * NH,
            "N6 box %s: inside out, it must cover the screen (%ld of %d px)", modeName(m),
            log.count(log.fill), NW * NH);
    }
    s.renderer().setCullSign(1.0f);
  }

  // ---- N7. silhouettes against cut faces ----
  // a box beside the eye, x 0.2..1.2, |y| <= 0.5, z -1..3, the plane at 0.3:
  // only its face at x = 0.2 faces the eye, cut by the plane, and its three
  // edges against back faces ink as silhouettes, under the outline with and
  // without its depth test: the far one, x = 86.7, rows 43 to 77, and the
  // top and bottom, from its ends out to the screen's edge. the fill lies
  // between them.
  {
    TD_BoxMesh boxMesh(1.0f, 1.0f, 4.0f);
    TD_Scene s;
    TD_Object box(boxMesh);
    s.add(box);
    box.setPosition(0.7f, 0.0f, 1.0f);
    eyeAtOrigin(s.camera, 0.3f);
    for (int dt = 0; dt < 2; ++dt) {
      CHECK(renderLog(s, log, TD_OUTLINE, dt == 1), "N7: render failed");
      CHECK(s.renderer().lastDrawCount() == 1, "N7: only the side facing the eye draws (%u)",
            s.renderer().lastDrawCount());
      long farEdge = 0, topBottom = 0, stray = 0;
      for (int y = 0; y < NH; ++y)
        for (int x = 0; x < NW; ++x) {
          if (!log.ink[y][x]) continue;
          const double u = x + 0.5, v = y + 0.5;
          // the far edge: x = 80 + 100 * 0.2 / 3; top and bottom: the lines
          // from it toward the eye, |v - 60| = 2.5 (u - 80)
          const bool onFar =
              std::fabs(u - (CX + F * 0.2 / 3.0)) <= 1.5 && std::fabs(v - CY) <= 18.0;
          const bool onSide = u > CX + 6.0 && std::fabs(std::fabs(v - CY) - 2.5 * (u - CX)) <= 2.5;
          farEdge += onFar;
          topBottom += onSide && !onFar;
          stray += !onFar && !onSide;
        }
      CHECK(farEdge >= 30, "N7 dt %d: the far edge must ink (%ld px)", dt, farEdge);
      CHECK(topBottom >= 2 * 25, "N7 dt %d: the top and bottom edges must ink (%ld px)", dt,
            topBottom);
      CHECK(stray == 0, "N7 dt %d: %ld ink px off the silhouette", dt, stray);
      CHECK(log.fill[60][110] && !log.fill[60][80],
            "N7 dt %d: the side fills, and nothing short of its far edge", dt);
    }
  }

  // ---- N8. a cut face's triangles in front draw as the draw loop's ----
  // a quad face whose first triangle lies wholly in front of the plane and
  // whose second crosses it, against a face of that first triangle alone:
  // the cut face's first triangle makes exactly the alone face's calls, its
  // corner shades bit for bit, in every mode that fills (shaded and cel
  // with an added light and bent corner normals, solid, the outline with
  // and without its depth test).
  {
    // a convex quad at y = -0.6, facing up: corners 0 (-1, 2), 1 (1, 2) and
    // 2 (1, 4) in front of the plane, 3 (-1, -1) behind it (x, z); its loop
    // 3 0 2 1, cut along 0-1 into (0 2 1), wholly in front, and (3 0 1).
    static const float qv[4][3] = {
        {-1.0f, -0.6f, 2.0f}, {1.0f, -0.6f, 2.0f}, {1.0f, -0.6f, 4.0f}, {-1.0f, -0.6f, -1.0f}};
    static const uint16_t qt[2][3] = {{0, 2, 1}, {3, 0, 1}};
    static const float qn[6][3] = {{0.3f, 0.9f, -0.3f}, {-0.2f, 0.95f, 0.2f}, {0.1f, 0.8f, 0.59f},
                                   {0.3f, 0.9f, -0.3f}, {0.0f, 1.0f, 0.0f},   {0.1f, 0.8f, 0.59f}};
    static const uint16_t qf[1][4] = {{0, 2, 0, 4}};
    static const uint16_t ql[4] = {3, 0, 2, 1};
    static const TD_Mesh quad = {qv, qt, qn, qf, ql, nullptr, 4, 2, 1, 4, 4.5f};
    static const uint16_t tf[1][4] = {{0, 1, 0, 3}};
    static const uint16_t tl[3] = {0, 2, 1};
    static const TD_Mesh tri = {qv, qt, qn, tf, tl, nullptr, 4, 1, 1, 3, 4.5f};
    CHECK(td_validateMesh(quad) && td_validateMesh(tri), "N8: meshes must validate");
    static SpanLog a, b;
    TD_Light extra;
    extra.setDirection(-1.2f, 0.3f);
    extra.setIntensity(0.4f);
    TD_Scene sa, sb;
    TD_Object oa(quad), ob(tri);
    sa.add(oa);
    sb.add(ob);
    sa.addLight(extra);
    for (TD_Scene *s : {&sa, &sb}) {
      eyeAtOrigin(s->camera, 0.5f);
      s->light.setDirection(0.4f, 0.9f);
      s->setAmbient(0.12f);
    }
    TD_Light extraB;
    extraB.setDirection(-1.2f, 0.3f);
    extraB.setIntensity(0.4f);
    sb.addLight(extraB);
    const TD_RenderMode modes[5] = {TD_SHADED, TD_CEL, TD_SOLID, TD_OUTLINE, TD_OUTLINE};
    for (int k = 0; k < 5; ++k) {
      for (TD_Scene *s : {&sa, &sb}) {
        s->setRenderMode(modes[k]);
        s->setOutlineDepthTest(k == 4);
        oa.setInk(false);
        ob.setInk(false);
      }
      a.n = b.n = 0;
      CHECK(sa.render(a) && sb.render(b), "N8.%d: render failed", k);
      CHECK(sa.renderer().lastDrawCount() == 1 && sa.renderer().lastNearSkipCount() == 0,
            "N8.%d: premise: the quad draws cut", k);
      CHECK(b.n > 10 && a.n > b.n, "N8.%d: premise: %d and %d calls", k, b.n, a.n);
      CHECK(std::memcmp(a.rec, b.rec, sizeof(a.rec[0]) * (size_t)b.n) == 0,
            "N8.%d: the cut face's triangle in front must draw as the face alone draws", k);
    }
  }

  // ---- N9. fuzz around the eye ----
  // boxes, spheres and levels placed around and through the eye, the plane
  // at 0.01..1, every mode, the outline's depth test either way, either
  // cull sign: every frame returns, plots nothing out of bounds, and draws
  // the same twice.
  {
    uint32_t seed = 0x5EED1234u;  // a stream of its own
    auto rnd = [&seed](float lo, float hi) {
      seed = seed * 1664525u + 1013904223u;
      return lo + (hi - lo) * ((seed >> 8) & 0xFFFFFF) / 16777216.0f;
    };
    TD_BoxMesh boxMesh;
    TD_SphereMesh sphereMesh(10, 5);
    TD_PlaneMesh planeMesh(2, 2);
    LevelU u(-0.1f);
    static NearLog again;
    long failed = 0, oob = 0, differ = 0, drawn = 0;
    for (int k = 0; k < 600; ++k) {
      TD_Scene scene;
      TD_Object a(boxMesh), b(sphereMesh), c(planeMesh), d(u.m);
      TD_Object *objs[4] = {&a, &b, &c, &d};
      for (TD_Object *o : objs) {
        scene.add(*o);
        o->setPosition(rnd(-1.0f, 1.0f), rnd(-1.0f, 1.0f), rnd(-1.0f, 2.0f));
        o->setRotation(rnd(-4.0f, 4.0f), rnd(-4.0f, 4.0f), rnd(-4.0f, 4.0f));
        o->setScale(rnd(0.5f, 4.0f));
        o->setFill(k % 7 != 0);
      }
      eyeAtOrigin(scene.camera, rnd(0.01f, 1.0f));
      scene.renderer().setCullSign(k % 5 == 0 ? -1.0f : 1.0f);
      const TD_RenderMode mode = (TD_RenderMode)(k % TD_RENDER_MODE_COUNT);
      failed += !renderLog(scene, log, mode, k % 2 == 0);
      failed += !renderLog(scene, again, mode, k % 2 == 0);
      oob += log.oob + again.oob;
      differ += !log.same(again);
      drawn += scene.renderer().lastDrawCount();
    }
    CHECK(failed == 0, "N9: %ld frames failed", failed);
    CHECK(oob == 0, "N9: %ld px out of bounds", oob);
    CHECK(differ == 0, "N9: %ld frames drew differently twice", differ);
    CHECK(drawn > 600, "N9: premise: the fuzz draws (%ld faces)", drawn);
  }

  CHECK(oobCount == oob0, "near suite plotted out of bounds");
}
