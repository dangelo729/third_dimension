// SPDX-License-Identifier: MIT
#include "TD_Renderer.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include "TD_Camera.h"
#include "TD_Config.h"
#include "TD_Scene.h"
#include "internal/td_edge_table.h"

// the engine. one geometry pipeline serves every render target: transform ->
// project -> per-triangle back-face cull -> one global painter sort -> Gouraud
// shade -> scanline spans across the render-target seam.
//
// the floating-point expression shapes in the transform, projection, and
// shading blocks below are pinned by bit-exact golden frame tests. translation
// is added after the full rotation dot products; projection multiplies before
// it divides; the shade formula evaluates left to right, and each added
// light's term ((1.0f - ambient) * d * el->intensity_, summed after the key
// light in add order) is a pinned shape too. an algebraically equivalent
// rewrite is a behavioral change here.

// one cached TD_OUTLINE edge table. the (nverts, nfaces, faceVertCount)
// checksum beside the pointer catches free-then-realloc mesh reuse cheaply;
// meshes that share topology arrays still get separate (identical) tables —
// a cleverer key isn't worth its bookkeeping at 3 B per loop slot.
struct TD_OutlineCacheEntry {
  const TD_Mesh *mesh;
  uint16_t nv, nf, nloop;
  TD_EdgeTable table;
};

// one baked TD_OUTLINE edge table handed in by setOutlineEdges: the view is
// copied, its arrays borrowed.
struct TD_BakedEdgesEntry {
  const TD_Mesh *mesh;
  TD_MeshEdges edges;
};

// a corner of a triangle or a line cut at the near plane, and then at the
// guard band: screen x and y, view depth z and its reciprocal w (exactly
// screen-linear across a plane, so a corner made on the band has its depth
// exact), and the shade s.
struct TD_ClipVert {
  float x, y, z, w, s;
};

// the most corners a cut triangle keeps: three, one more at the near plane,
// and one more at each of the band's four edges; the margin holds what
// rounding on a near-degenerate polygon might add, and past it a corner is
// dropped, never written out of bounds.
static const int TD_CLIP_CAP = 12;

// faceZ_ of a face cut by the near plane until it is recorded: below the
// skip sentinel, so the record loop passes it over as it passes a skipped
// face, and the cut pass after it keys and records it.
static const float TD_CUT_MARK = -2e30f;

// the plain outline frame (drawOutlinePlain) takes only vertices nearer
// than this: a face's mean depth over such a loop is finite, so no face of
// the frame would have been skipped for its key.
static const float TD_PLAIN_FAR = 1e30f;

// fillTri's column test reads corners within this many pixels of 0: there
// an edge's x on a row, found from its corners in float, is within 4e-4 px
// of the span between them.
static const float TD_NARROW_REACH = 1024.0f;

// facing bits (faceFront_), meaningful only while drawing a TD_OUTLINE frame.
// UNKNOWN covers faces the record loop never classified (near-skipped, or a
// decal's slot): the neighbor isn't drawn, so an edge against it inks as the
// boundary of drawn geometry. a face cut by the near plane is classified,
// from view space, by the cut pass.
enum : uint8_t {
  TD_FACING_BACK = 0,
  TD_FACING_FRONT = 1,
  TD_FACING_UNKNOWN = 2,
};

TD_Renderer::TD_Renderer() {
  // all members carry in-class defaults; working buffers stay null until the
  // first reserve()/render() grows them.
}

TD_Renderer::~TD_Renderer() {
  // working buffers are renderer-owned; releasing here keeps the
  // declare-a-global Arduino idiom leak-free.
  releaseBuffers();
  free(baked_);
}

bool TD_Renderer::reserve(uint32_t maxVerts, uint32_t maxFaces, uint16_t maxObjects) {
  // setup-time pre-allocation so failure is visible at init instead of
  // mid-run: delegates to the same exact-fit grower the render path uses.
  // sizing: 12 B/vertex + 17 B/face + ~108 B/object over the largest scene.
  return ensureCapacity(maxVerts, maxFaces, maxObjects);
}

void TD_Renderer::releaseBuffers() {
  // returns all working memory between scenes; the next reserve()/render()
  // regrows lazily through ensureCapacity. the per-vertex arrays are one
  // allocation — sy_/sz_ alias into sx_'s block, so only sx_ is freed.
  // safe to call at any time between frames (free(nullptr) is a no-op).
  free(sx_);
  sx_ = sy_ = sz_ = nullptr;
  capV_ = 0;
  free(faceZ_);
  faceZ_ = nullptr;
  free(rec_);
  rec_ = nullptr;
  free(faceFront_);
  faceFront_ = nullptr;
  capF_ = 0;
  free(objs_);
  objs_ = nullptr;
  capObj_ = 0;
  free(depth_);
  depth_ = nullptr;
  capDepth_ = 0;
  free(groups_);
  groups_ = nullptr;
  capGroups_ = 0;
  invalidateOutline(nullptr);
  free(outlineCache_);
  outlineCache_ = nullptr;
  outlineCap_ = 0;
}

bool TD_Renderer::ensureCapacity(uint32_t nv, uint32_t nf, uint16_t nobj) {
  // exact-fit high-water growth: a block is replaced only when the request
  // exceeds its capacity, and then to exactly the requested size — the
  // footprint is a deterministic function of the largest scene seen. every
  // replacement is allocated into a temporary and the members reassigned only
  // on success, so a failed grow leaves all prior buffers valid and the frame
  // aborts having drawn nothing.
  if (nv > capV_) {
    if (nv > 0x0FFFFFFFu) return false;  // 3*nv floats must fit size_t on 32-bit MCUs
    float *p = (float *)malloc((size_t)nv * 3u * sizeof(float));
    if (!p) return false;
    free(sx_);
    sx_ = p;
    sy_ = p + nv;
    sz_ = p + 2u * nv;
    capV_ = nv;
  }
  if (nf > capF_) {
    if (nf > 0x0FFFFFFFu) return false;
    float *pz = (float *)malloc((size_t)nf * sizeof(float));
    if (!pz) return false;
    DrawRec *pr = (DrawRec *)malloc((size_t)nf * sizeof(DrawRec));
    if (!pr) {
      free(pz);
      return false;
    }
    uint8_t *pf = (uint8_t *)malloc((size_t)nf);
    if (!pf) {
      free(pz);
      free(pr);
      return false;
    }
    free(faceZ_);
    faceZ_ = pz;
    free(rec_);
    rec_ = pr;
    free(faceFront_);
    faceFront_ = pf;
    capF_ = nf;
  }
  if (nobj > capObj_) {
    ObjFrame *po = (ObjFrame *)malloc((size_t)nobj * sizeof(ObjFrame));
    if (!po) return false;
    free(objs_);
    objs_ = po;
    capObj_ = nobj;
  }
  return true;
}

// scene-list filter: an object takes part in the frame when it is visible and
// its mesh has geometry. empty meshes (failed primitive builds) render as a
// safe no-op through this check alone.
static inline bool tdKeepObject(const TD_Object &o) {
  const TD_Mesh &m = o.mesh();
  return o.visible() && m.nverts != 0 && m.ntris != 0 && m.nfaces != 0;
}

// the TD_OUTLINE depth buffer: one float per target pixel, grown to the
// largest target seen. a grow frees the old buffer before allocating the
// larger, so the two are never held at once: a new buffer is cleared
// before use, so nothing in the old one is kept. a failed grow leaves no
// buffer (capacity 0), and render() fails as for any other buffer.
bool TD_Renderer::ensureDepth(uint32_t npix) {
  if (npix <= capDepth_) return true;
  if (npix > 0x0FFFFFFFu) return false;
  free(depth_);
  depth_ = nullptr;
  capDepth_ = 0;
  depthClearPending_ = true;  // a new buffer holds nothing the depth test can keep
  float *p = (float *)malloc((size_t)npix * sizeof(float));
  if (!p) return false;
  depth_ = p;
  capDepth_ = npix;
  return true;
}

// the TD_OUTLINE line-group buffer beside it: one byte per target pixel,
// grown the same way, the old freed first, allocated only for a frame with
// a line group. it starts zeroed (no group), which is what every fill
// drawn before it in a depth-tested frame would have stamped.
bool TD_Renderer::ensureGroups(uint32_t npix) {
  if (npix <= capGroups_) return true;
  if (npix > 0x0FFFFFFFu) return false;
  free(groups_);
  groups_ = nullptr;
  capGroups_ = 0;
  uint8_t *p = (uint8_t *)malloc((size_t)npix);
  if (!p) return false;
  memset(p, 0, (size_t)npix);
  groups_ = p;
  capGroups_ = npix;
  return true;
}

// ---- TD_OUTLINE edge-table cache -------------------------------------------

void TD_Renderer::setOutlineCrease(float radians) {
  // crease flags are baked into the tables at build, so a changed angle
  // makes every cached table stale; an equal set is a no-op.
  if (radians == outlineCrease_) return;
  outlineCrease_ = radians;
  invalidateOutline(nullptr);
}

void TD_Renderer::setOutlineDepthTest(bool on) {
  // the two settings keep different contents in the depth buffer, so a
  // switch clears it at the next pass; an equal set is a no-op, so setting
  // it between the passes of a frame keeps that frame's depth.
  if (on == outlineDepthTest_) return;
  outlineDepthTest_ = on;
  depthClearPending_ = true;
}

void TD_Renderer::invalidateOutline(const TD_Mesh *mesh) {
  if (mesh == nullptr) {
    for (uint16_t i = 0; i < outlineCount_; ++i) outlineCache_[i].table.release();
    outlineCount_ = 0;
    return;
  }
  for (uint16_t i = 0; i < outlineCount_; ++i) {
    if (outlineCache_[i].mesh == mesh) {
      outlineCache_[i].table.release();
      outlineCache_[i] = outlineCache_[outlineCount_ - 1];
      --outlineCount_;
      return;
    }
  }
}

bool TD_Renderer::setOutlineEdges(const TD_Mesh &mesh, const TD_MeshEdges &edges) {
  // checked once here so the draw loop can trust every opp entry as a face
  // index, the way it trusts a validated mesh.
  if (edges.nverts != mesh.nverts || edges.nfaces != mesh.nfaces ||
      edges.faceVertCount != mesh.faceVertCount)
    return false;
  if (edges.faceVertCount != 0 && (edges.opp == nullptr || edges.flags == nullptr)) return false;
  for (uint32_t i = 0; i < edges.faceVertCount; ++i)
    if (edges.opp[i] != TD_EDGE_NONE && edges.opp[i] >= edges.nfaces) return false;
  for (uint16_t i = 0; i < bakedCount_; ++i) {
    if (baked_[i].mesh == &mesh) {
      baked_[i].edges = edges;
      return true;
    }
  }
  TD_BakedEdgesEntry *p =
      (TD_BakedEdgesEntry *)realloc(baked_, (size_t)(bakedCount_ + 1) * sizeof(TD_BakedEdgesEntry));
  if (!p) return false;
  baked_ = p;
  baked_[bakedCount_].mesh = &mesh;
  baked_[bakedCount_].edges = edges;
  ++bakedCount_;
  return true;
}

const TD_MeshEdges *TD_Renderer::bakedEdges(const TD_Mesh &mesh) const {
  for (uint16_t i = 0; i < bakedCount_; ++i) {
    const TD_BakedEdgesEntry &b = baked_[i];
    if (b.mesh != &mesh) continue;
    if (b.edges.nverts == mesh.nverts && b.edges.nfaces == mesh.nfaces &&
        b.edges.faceVertCount == mesh.faceVertCount && b.edges.crease == outlineCrease_)
      return &b.edges;
    return nullptr;
  }
  return nullptr;
}

const TD_EdgeTable *TD_Renderer::findEdgeTable(const TD_Mesh &mesh) const {
  // linear scan, once per inked face: scenes hold a handful of distinct
  // meshes.
  for (uint16_t i = 0; i < outlineCount_; ++i) {
    const TD_OutlineCacheEntry &e = outlineCache_[i];
    if (e.mesh == &mesh && e.nv == mesh.nverts && e.nf == mesh.nfaces &&
        e.nloop == mesh.faceVertCount)
      return &e.table;
  }
  return nullptr;
}

bool TD_Renderer::ensureEdgeTable(const TD_Mesh &mesh) {
  if (bakedEdges(mesh)) return true;  // a baked table stands in: nothing to build
  for (uint16_t i = 0; i < outlineCount_; ++i) {
    TD_OutlineCacheEntry &e = outlineCache_[i];
    if (e.mesh != &mesh) continue;
    if (e.nv == mesh.nverts && e.nf == mesh.nfaces && e.nloop == mesh.faceVertCount)
      return true;
    // same address, different counts: the storage was reused for another
    // mesh — rebuild in place. a failed build drops the entry so the cache
    // never carries a stale table.
    e.table.release();
    if (!e.table.build(mesh, outlineCrease_)) {
      outlineCache_[i] = outlineCache_[outlineCount_ - 1];
      --outlineCount_;
      return false;
    }
    e.nv = mesh.nverts;
    e.nf = mesh.nfaces;
    e.nloop = mesh.faceVertCount;
    return true;
  }
  if (outlineCount_ == outlineCap_) {
    // exact-fit growth, one entry at a time: new distinct meshes are rare.
    uint16_t cap = (uint16_t)(outlineCap_ + 1);
    TD_OutlineCacheEntry *p =
        (TD_OutlineCacheEntry *)realloc(outlineCache_, (size_t)cap * sizeof(TD_OutlineCacheEntry));
    if (!p) return false;
    outlineCache_ = p;
    outlineCap_ = cap;
  }
  TD_OutlineCacheEntry &e = outlineCache_[outlineCount_];
  e.mesh = &mesh;
  e.nv = mesh.nverts;
  e.nf = mesh.nfaces;
  e.nloop = mesh.faceVertCount;
  e.table = TD_EdgeTable{};
  if (!e.table.build(mesh, outlineCrease_)) return false;
  ++outlineCount_;
  return true;
}

bool TD_Renderer::prebuildOutline(const TD_Scene &scene) {
  for (const TD_Object *o = scene.firstObject(); o; o = o->next_) {
    if (!tdKeepObject(*o) || !o->ink()) continue;  // an inkless object needs no table
    if (!ensureEdgeTable(o->mesh())) return false;
  }
  return true;
}

bool TD_Renderer::render(const TD_Scene &scene, TD_Camera &camera, TD_RenderTarget &target) {
  // one complete frame is exactly one beginFrame..endFrame bracket around
  // one pass. everything fallible runs in prepare() before the bracket
  // opens, so a failed render leaves the target completely untouched — not
  // even auto-cleared (auto-clear is the built-in targets' own beginFrame
  // behavior, never the renderer's).
  if (!prepare(scene, camera, target)) return false;
  if (!target.beginFrame()) {
    status_ = TD_ERR_NO_TARGET;
    return false;
  }
  depthClearPending_ = true;  // a whole frame: under the depth test it starts empty
  drawFrame(scene, camera, target);
  // endFrame always closes an opened bracket: diffusion targets quantize
  // exactly once per frame.
  target.endFrame();
  return true;
}

bool TD_Renderer::renderPass(const TD_Scene &scene, TD_Camera &camera, TD_RenderTarget &target) {
  // the caller owns the frame bracket; a false return means nothing was
  // drawn into it (the reason is in lastStatus()).
  if (!prepare(scene, camera, target)) return false;
  drawFrame(scene, camera, target);
  return true;
}

bool TD_Renderer::prepare(const TD_Scene &scene, TD_Camera &camera, TD_RenderTarget &target) {
  lastDrawn_ = 0;
  lastSkipped_ = 0;

  // everything that can fail happens here, before any pixel is touched.
  int16_t tw = target.width(), th = target.height();
  if (tw <= 0 || th <= 0) {
    status_ = TD_ERR_NO_TARGET;
    return false;
  }
  tw_ = tw;
  th_ = th;

  uint32_t totalV = 0, totalF = 0, nObj = 0;
  for (const TD_Object *o = scene.firstObject(); o; o = o->next_) {
    if (!tdKeepObject(*o)) continue;
    totalV += o->mesh().nverts;  // uint32 sums: scene totals may exceed u16
    totalF += o->mesh().nfaces;
    ++nObj;
  }
  if (nObj == 0) {
    status_ = TD_OK;  // an empty scene renders nothing, successfully
    return true;
  }
  if (nObj > 0xFFFFu || !ensureCapacity(totalV, totalF, (uint16_t)nObj)) {
    status_ = TD_ERR_ALLOC;
    return false;
  }

  // TD_OUTLINE edge tables for every kept mesh and the depth buffer for this
  // target, still before any pixel: a failed build aborts with the target
  // untouched, exactly like the working buffers (allocate-before-any-pixel
  // contract). cached tables are free.
  if (mode_ == TD_OUTLINE) {
    for (const TD_Object *o = scene.firstObject(); o; o = o->next_) {
      if (!tdKeepObject(*o) || !o->ink()) continue;  // an inkless object needs no table
      if (!ensureEdgeTable(o->mesh())) {
        status_ = TD_ERR_ALLOC;
        return false;
      }
    }
    if (!ensureDepth((uint32_t)tw_ * (uint32_t)th_)) {
      status_ = TD_ERR_ALLOC;
      return false;
    }
    // the line-group buffer, for a frame with a line group.
    bool grouped = false;
    for (const TD_Object *o = scene.firstObject(); o; o = o->next_)
      grouped = grouped || (tdKeepObject(*o) && o->inkGroup() != 0);
    if (grouped && !ensureGroups((uint32_t)tw_ * (uint32_t)th_)) {
      status_ = TD_ERR_ALLOC;
      return false;
    }
  }

  // scene bound sphere for camera auto-fit: AABB center of the per-object
  // world spheres (position, |scale| * mesh bound radius), then the tightest
  // radius around that center.
  float mn[3] = {0.0f, 0.0f, 0.0f}, mx[3] = {0.0f, 0.0f, 0.0f};
  bool firstSphere = true;
  for (const TD_Object *o = scene.firstObject(); o; o = o->next_) {
    if (!tdKeepObject(*o)) continue;
    float r = fabsf(o->scale()) * td_meshBoundRadius(o->mesh());
    float pos[3] = {o->x(), o->y(), o->z()};
    for (int k = 0; k < 3; ++k) {
      float lo = pos[k] - r, hi = pos[k] + r;
      if (firstSphere || lo < mn[k]) mn[k] = lo;
      if (firstSphere || hi > mx[k]) mx[k] = hi;
    }
    firstSphere = false;
  }
  TD_Vec3 sceneC = {(mn[0] + mx[0]) * 0.5f, (mn[1] + mx[1]) * 0.5f, (mn[2] + mx[2]) * 0.5f};
  float sceneR = 0.0f;
  for (const TD_Object *o = scene.firstObject(); o; o = o->next_) {
    if (!tdKeepObject(*o)) continue;
    float r = fabsf(o->scale()) * td_meshBoundRadius(o->mesh());
    float d = tdLength(tdSub(tdVec3(o->x(), o->y(), o->z()), sceneC)) + r;
    if (d > sceneR) sceneR = d;
  }

  // resolve camera intent (auto-fit latch, orbit pose, focal) against this
  // frame's target dimensions and scene bounds.
  if (!camera.resolve(tw_, th_, sceneC, sceneR)) {
    status_ = TD_ERR_BAD_CAMERA;
    return false;
  }

  status_ = TD_OK;
  return true;
}

void TD_Renderer::drawFrame(const TD_Scene &scene, const TD_Camera &camera,
                            TD_RenderTarget &target) {
  // the camera's resolved rotation already maps world to view (rows = right,
  // up, forward). lighting stays in world space: rotations preserve dot
  // products, so shading with unrotated light and object-rotated normals is
  // identical to view-space shading and cheaper.
  const TD_Mat3 &Rv = camera.rot_;
  const TD_Vec3 eye = camera.eye_;
  const float focal = camera.focalPx_;
  const float pcx = camera.cx_, pcy = camera.cy_;
  const float nearZ = camera.nearSkip_;
  // a face that crosses the near plane is clipped at it while the plane is
  // in front of the eye; at 0 or below (or NaN) there is no plane to clip
  // at, and a face with a corner behind it is skipped whole.
  const bool clipOn = nearZ > 0.0f;
  near_ = nearZ;
  invNear_ = clipOn ? 1.0f / nearZ : 0.0f;
  focal_ = focal;
  pcx_ = pcx;
  pcy_ = pcy;
  bool crossed = false;  // some face of the frame crosses the plane, and is kept
  inkMesh_ = nullptr;
  inkKeys_ = true;
  lastPlain_ = false;

  // a plain outline frame is the same in any face order (drawOutlinePlain),
  // so it is neither keyed nor sorted: TD_OUTLINE with no depth test, every
  // kept object filled and not white, with no face attributes (so no decal
  // and no white face) and of one base color, and, found by the transform
  // below, every vertex in front of the near plane and nearer than
  // TD_PLAIN_FAR.
  bool plain = mode_ == TD_OUTLINE && !outlineDepthTest_;
  const TD_Object *first = nullptr;
  for (const TD_Object *o = scene.firstObject(); o && plain; o = o->next_) {
    if (!tdKeepObject(*o)) continue;
    if (!first) first = o;
    plain = o->fill() && o->material() != TD_MATERIAL_WHITE && o->mesh().fattr == nullptr &&
            o->color() == first->color();
  }
  const bool plainAsked = plain;

  // per-object transform into the shared buffers
  uint32_t vertBase = 0, faceBase = 0;
  uint16_t nKept = 0;
  for (const TD_Object *o = scene.firstObject(); o; o = o->next_) {
    if (!tdKeepObject(*o)) continue;
    const TD_Mesh &msh = o->mesh();
    ObjFrame &of = objs_[nKept];
    of.mesh = &msh;
    of.scale = o->scale();
    of.vertBase = vertBase;
    of.faceBase = faceBase;
    of.baseColor = o->color();
    of.objectIdx = nKept;
    of.material = (uint8_t)o->material();
    of.ink = o->ink();
    of.fill = o->fill();
    of.group = o->inkGroup();
    of.N = tdEulerXYZ(o->rotX(), o->rotY(), o->rotZ());  // normals: rotation only
    of.M = tdMat3ScaleUniform(tdMat3Mul(Rv, of.N), o->scale());
    of.T = tdMat3MulVec(Rv, tdSub(tdVec3(o->x(), o->y(), o->z()), eye));

    const TD_Mat3 &M = of.M;
    const TD_Vec3 T = of.T;
    for (uint16_t i = 0; i < msh.nverts; ++i) {
      float vx = msh.verts[i][0], vy = msh.verts[i][1], vz = msh.verts[i][2];
      // rotate/scale first, translate after the full dot products — pinned
      // evaluation order.
      float wx = M.m[0] * vx + M.m[1] * vy + M.m[2] * vz;
      float wy = M.m[3] * vx + M.m[4] * vy + M.m[5] * vz;
      float wz = M.m[6] * vx + M.m[7] * vy + M.m[8] * vz;
      float px = wx + T.x, py = wy + T.y, pz = wz + T.z;
      uint32_t gi = vertBase + i;
      sz_[gi] = pz;
      if (pz < nearZ) {  // the face pass below clips or skips their faces
        sx_[gi] = 0.0f;
        sy_[gi] = 0.0f;
        plain = false;
        continue;
      }
      if (!(pz < TD_PLAIN_FAR)) plain = false;  // or not finite
      sx_[gi] = pcx + focal * px / pz;  // multiply before divide
      sy_[gi] = pcy - focal * py / pz;  // the one y-flip in the library
    }

    // the faces' keys now, or, for a frame that began plain, after the loop
    // if it did not stay so
    if (!plainAsked) faceKeys(nKept, clipOn, nearZ, crossed);

    vertBase += msh.nverts;
    faceBase += msh.nfaces;
    ++nKept;
  }
  // nothing to draw: prepare sized no buffer for this pass, so it touches
  // none (the outline depth buffer may be unallocated or smaller than the
  // target).
  if (nKept == 0) return;

  if (plain) {
    lastPlain_ = true;
    drawOutlinePlain(target, nKept);
    return;
  }
  if (plainAsked)
    for (uint16_t oi = 0; oi < nKept; ++oi) faceKeys(oi, clipOn, nearZ, crossed);

  // frontness is tested per triangle: a non-planar quad's fan triangles may
  // disagree, and the face draws if any of them fronts. decal faces join the
  // second draw group, keyed by their own depth pulled nearer per layer; the
  // bias is model-units by intent, so it scales with the object.
  //
  // under TD_OUTLINE only, the per-face facing result is also recorded (for
  // the ink pass's silhouette test) and decal faces are skipped whole —
  // their loop edges are unshared and would ink as permanent boundary
  // rectangles. a fill-less object's back faces get records too, stored
  // BACK, so the ink pass draws their crease and boundary edges. other modes
  // take no memset and no stores: the disabled path stays byte-identical.
  //
  // a face cut by the near plane is passed over here (its key the cut mark)
  // and recorded by the cut pass below.
  const bool outlineMode = mode_ == TD_OUTLINE;
  if (outlineMode) memset(faceFront_, TD_FACING_UNKNOWN, (size_t)faceBase);
  uint32_t nRec = 0;
  uint32_t fBase = 0;
  for (uint16_t oi = 0; oi < nKept; ++oi) {
    const ObjFrame &of = objs_[oi];
    const TD_Mesh &msh = *of.mesh;
    const uint32_t vb = of.vertBase;
    for (uint16_t f = 0; f < msh.nfaces; ++f) {
      float fz = faceZ_[fBase + f];
      if (fz <= -1e29f) continue;  // near-skip sentinel (facing stays UNKNOWN)
      if (outlineMode && msh.fattr && msh.fattr[f].host != TD_NO_HOST) continue;
      uint16_t triStart = msh.faces[f][0], triCount = msh.faces[f][1];
      bool anyFront = false;
      for (uint16_t t = triStart; t < triStart + triCount && !anyFront; ++t) {
        uint16_t a = msh.tris[t][0], b = msh.tris[t][1], c = msh.tris[t][2];
        float ax = sx_[vb + a], ay = sy_[vb + a];
        float cross =
            (sx_[vb + b] - ax) * (sy_[vb + c] - ay) - (sy_[vb + b] - ay) * (sx_[vb + c] - ax);
        anyFront = cullSign_ * cross > 0.0f;
      }
      if (outlineMode)
        faceFront_[fBase + f] = anyFront ? TD_FACING_FRONT : TD_FACING_BACK;
      if (!anyFront && (!outlineMode || of.fill)) continue;

      float zkey = fz;
      uint8_t grp = 0;
      if (msh.fattr && msh.fattr[f].host != TD_NO_HOST) {
        grp = 1;
        // bias by the scale magnitude: the pull must always move decals
        // nearer, and a mirrored (negative-scale) object must not invert
        // its decal stacking order.
        zkey -= (float)(msh.fattr[f].layer + 1) * TD_DECAL_BIAS * fabsf(of.scale);
      }
      rec_[nRec].z = zkey;
      rec_[nRec].obj = oi;
      rec_[nRec].face = f;
      rec_[nRec].grp = grp;
      ++nRec;
    }
    fBase += msh.nfaces;
  }

  // the cut pass, in a frame with a face cut by the near plane: each such
  // face keyed over its loop clipped at the plane (cutKey), the key kept
  // negated in faceZ_, which marks it cut for the draw and ink passes (with
  // a plane to clip at every other key is at least its distance, above 0),
  // its facing taken from view space (cutFront: a triangle with a corner
  // behind faces the eye by its view-space corners, its projection being
  // meaningless), and recorded as the record loop records any face.
  fBase = 0;
  for (uint16_t oi = 0; oi < nKept && crossed; ++oi) {
    const ObjFrame &of = objs_[oi];
    const TD_Mesh &msh = *of.mesh;
    for (uint16_t f = 0; f < msh.nfaces; ++f) {
      if (faceZ_[fBase + f] != TD_CUT_MARK) continue;
      const float fz = cutKey(msh, of.vertBase, msh.faces[f][2], msh.faces[f][3]);
      faceZ_[fBase + f] = -fz;
      if (outlineMode && msh.fattr && msh.fattr[f].host != TD_NO_HOST) continue;
      const bool anyFront = cutFront(of, msh.faces[f][0], msh.faces[f][1]);
      if (outlineMode)
        faceFront_[fBase + f] = anyFront ? TD_FACING_FRONT : TD_FACING_BACK;
      if (!anyFront && (!outlineMode || of.fill)) continue;
      float zkey = fz;
      uint8_t grp = 0;
      if (msh.fattr && msh.fattr[f].host != TD_NO_HOST) {
        grp = 1;
        zkey -= (float)(msh.fattr[f].layer + 1) * TD_DECAL_BIAS * fabsf(of.scale);
      }
      rec_[nRec].z = zkey;
      rec_[nRec].obj = oi;
      rec_[nRec].face = f;
      rec_[nRec].grp = grp;
      ++nRec;
    }
    fBase += msh.nfaces;
  }

  // one global painter sort
  if (nRec != 0)
    std::sort(rec_, rec_ + nRec, [](const DrawRec &a, const DrawRec &b) { return farFirst(a, b); });

  // shade + draw back-to-front
  const TD_Vec3 L = scene.light.direction();
  const float lightIntensity = scene.light.intensity();
  // added lights: the list head, read once per frame beside the other scene
  // latches; the chain is walked per lit corner in add order.
  const TD_Light *extraLights = scene.firstExtraLight();
  const float ambient = scene.ambient();

  // cel banding applies only to LIT gouraud fills; ambient >= 1 collapses
  // every band to 1.0, so the frame degrades to flat-lit fills. latched per
  // drawFrame — the latch never survives from a prior frame or pass.
  celAmbient_ = ambient;
  celFrameOn_ = mode_ == TD_CEL && 1.0f - ambient > 0.0f;

  // TD_OUTLINE keeps the nearest fill depth per pixel across the frame; the
  // ink pass after the fills tests every edge pixel against it.
  depthOn_ = false;
  groupsOn_ = false;
  depthTestOn_ = outlineMode && outlineDepthTest_;
  groupsStamp_ = false;
  if (depthTestOn_) {
    // under the depth test the buffer holds 1/z (0 empty) and persists
    // across passes; a pending clear lands here. prepare sizes the buffers
    // only for a non-empty scene, so an empty pass never touches them and
    // leaves the clear pending. the group buffer, once it covers the target,
    // is cleared with the depth and stamped by every passing fill.
    if (nKept != 0) {
      const uint32_t npix = (uint32_t)tw_ * (uint32_t)th_;
      for (uint16_t oi = 0; oi < nKept; ++oi) groupsOn_ = groupsOn_ || objs_[oi].group != 0;
      groupsStamp_ = groups_ != nullptr && capGroups_ >= npix;
      if (depthClearPending_ || tw_ != depthW_ || th_ != depthH_) {
        memset(depth_, 0, (size_t)npix * sizeof(float));  // all-zero bits are 0.0f
        if (groupsStamp_) memset(groups_, 0, (size_t)npix);
        depthClearPending_ = false;
        depthW_ = tw_;
        depthH_ = th_;
      }
    }
  } else if (outlineMode) {
    const uint32_t npix = (uint32_t)tw_ * (uint32_t)th_;
    for (uint32_t i = 0; i < npix; ++i) depth_[i] = FLT_MAX;
    // beside each depth, the line group of the fill that wrote it (prepare
    // sized the buffer for any frame with one).
    for (uint16_t oi = 0; oi < nKept; ++oi) groupsOn_ = groupsOn_ || objs_[oi].group != 0;
    if (groupsOn_)
      for (uint32_t i = 0; i < npix; ++i) groups_[i] = 0;
  }

  for (uint32_t i = 0; i < nRec; ++i) {
    const DrawRec &r = rec_[i];
    const ObjFrame &of = objs_[r.obj];
    const TD_Mesh &msh = *of.mesh;
    const uint32_t vb = of.vertBase;
    uint16_t triStart = msh.faces[r.face][0], triCount = msh.faces[r.face][1];
    uint16_t loopStart = msh.faces[r.face][2], loopCount = msh.faces[r.face][3];
    const bool cut = crossed && faceZ_[of.faceBase + r.face] < 0.0f;  // by the near plane

    // whole-object material override; lit defers to the mesh's per-face
    // attributes. wireframe edges always draw as lit (base-colored lines on
    // color targets, saturated on mono).
    uint8_t mat = of.material != TD_MATERIAL_LIT
                      ? of.material
                      : (msh.fattr ? msh.fattr[r.face].mat : (uint8_t)TD_MATERIAL_LIT);

    if (outlineMode) {
      // fill pass: the face at the background shade, its view depth written
      // per pixel for the ink pass that follows the loop. WHITE faces fill
      // at 2.0 instead (a face's opt-in to solid white — the eyeball case),
      // keeping WHITE's unconditionally-lit contract; everything else fills
      // at 0.0. a fill-less object's faces fill nothing and write no depth.
      if (!of.fill) continue;
      celSpanOn_ = false;
      const bool whiteFill = mat == TD_MATERIAL_WHITE;
      TD_MaterialCtx ctx;
      ctx.mat = whiteFill ? (uint8_t)TD_MATERIAL_WHITE : (uint8_t)TD_MATERIAL_BLACK;
      ctx.mode = mode_;
      ctx.baseColor = of.baseColor;
      ctx.objectIdx = r.obj;
      ctx.faceIdx = r.face;
      target.setMaterial(ctx);
      depthOn_ = true;
      depthFlat_ = whiteFill ? 2.0f : 0.0f;
      depthGroup_ = of.group;
      if (cut) {  // its loop crosses the near plane: filled clipped
        fillCutFace(target, scene, of, r.face, mat);
        depthOn_ = false;
        continue;
      }
      if (depthTestOn_) {
        // under the depth test the interpolant is 1/z, which is exactly
        // screen-linear across a planar triangle.
        for (uint16_t t = triStart; t < triStart + triCount; ++t) {
          uint16_t a = msh.tris[t][0], b = msh.tris[t][1], c = msh.tris[t][2];
          fillTri(target, sx_[vb + a], sy_[vb + a], 1.0f / sz_[vb + a], sx_[vb + b], sy_[vb + b],
                  1.0f / sz_[vb + b], sx_[vb + c], sy_[vb + c], 1.0f / sz_[vb + c]);
        }
        depthOn_ = false;
        continue;
      }
      for (uint16_t t = triStart; t < triStart + triCount; ++t) {
        // every fan triangle fills — the per-triangle re-cull is skipped so
        // a non-planar face leaves no coverage holes for hidden lines to
        // show through. the interpolant is view depth, the shade is flat.
        uint16_t a = msh.tris[t][0], b = msh.tris[t][1], c = msh.tris[t][2];
        fillTri(target, sx_[vb + a], sy_[vb + a], sz_[vb + a], sx_[vb + b], sy_[vb + b],
                sz_[vb + b], sx_[vb + c], sy_[vb + c], sz_[vb + c]);
      }
      depthOn_ = false;
      continue;
    }

    // quantization is scoped to LIT fills: BLACK/WHITE sentinel shades flow
    // through the untouched span path.
    celSpanOn_ = celFrameOn_ && mat == TD_MATERIAL_LIT;
    TD_MaterialCtx ctx;
    ctx.mat = mode_ == TD_WIREFRAME ? (uint8_t)TD_MATERIAL_LIT : mat;
    ctx.mode = mode_;
    ctx.baseColor = of.baseColor;
    ctx.objectIdx = r.obj;
    ctx.faceIdx = r.face;
    target.setMaterial(ctx);

    if (mode_ != TD_WIREFRAME && of.fill && cut) {  // its loop crosses the near plane
      fillCutFace(target, scene, of, r.face, mat);
    } else if (mode_ != TD_WIREFRAME && of.fill) {  // a fill-less face goes straight to its ink
      for (uint16_t t = triStart; t < triStart + triCount; ++t) {
        uint16_t a = msh.tris[t][0], b = msh.tris[t][1], c = msh.tris[t][2];
        float ax = sx_[vb + a], ay = sy_[vb + a];
        float bx = sx_[vb + b], by = sy_[vb + b];
        float ccx = sx_[vb + c], ccy = sy_[vb + c];
        float cross = (bx - ax) * (ccy - ay) - (by - ay) * (ccx - ax);
        if (cullSign_ * cross <= 0.0f) continue;  // back-facing fan triangle

        // corner shades: 2.0 saturates every dither (solid fill, white);
        // 0.0 never lights (black); lit in shaded and cel modes gets Gouraud
        // clamp(ambient + (1 - ambient) * max(0, n·L) * intensity) with the
        // normal rotated by the object rotation only (world-space shading),
        // plus, per added light, (1 - ambient) * max(0, n·Li) * intensity_i,
        // summed in add order before the clamp.
        // cel keeps the corner shades continuous — quantization happens per
        // span, after interpolation, in celFillSpan.
        float sh[3] = {2.0f, 2.0f, 2.0f};
        if (mat == TD_MATERIAL_BLACK) {
          sh[0] = sh[1] = sh[2] = 0.0f;
        } else if ((mode_ == TD_SHADED || mode_ == TD_CEL) && mat == TD_MATERIAL_LIT) {
          const TD_Mat3 &N = of.N;
          for (int k = 0; k < 3; ++k) {
            const float *cn = msh.cnorms[3 * t + k];
            float nx = N.m[0] * cn[0] + N.m[1] * cn[1] + N.m[2] * cn[2];
            float ny = N.m[3] * cn[0] + N.m[4] * cn[1] + N.m[5] * cn[2];
            float nz = N.m[6] * cn[0] + N.m[7] * cn[1] + N.m[8] * cn[2];
            float diff = nx * L.x + ny * L.y + nz * L.z;
            if (diff < 0.0f) diff = 0.0f;
            float lit = ambient + (1.0f - ambient) * diff * lightIntensity;
            // each added light contributes its own clamped diffuse term, in
            // add order; the loop is empty when no lights were added.
            for (const TD_Light *el = extraLights; el; el = el->next_) {
              float d = nx * el->dir_.x + ny * el->dir_.y + nz * el->dir_.z;
              if (d < 0.0f) d = 0.0f;
              lit += (1.0f - ambient) * d * el->intensity_;
            }
            sh[k] = lit > 1.0f ? 1.0f : lit;
          }
        }
        fillTri(target, ax, ay, sh[0], bx, by, sh[1], ccx, ccy, sh[2]);
      }
    }
    if (!of.ink) continue;  // it filled; it draws no line
    if (mode_ == TD_SOLID || (mode_ == TD_CEL && celInk_ == TD_CEL_INK_BLACK)) {
      // true-edge outlines at exact shade 0.0; the material context is
      // re-latched to black so color targets draw them in the exact palette.
      ctx.mat = TD_MATERIAL_BLACK;
      target.setMaterial(ctx);
      if (cut) outlineCutLoop(target, of, loopStart, loopCount, 0.0f);
      else outlineLoop(target, of, loopStart, loopCount, 0.0f);
    } else if (mode_ == TD_CEL && celInk_ == TD_CEL_INK_WHITE) {
      // light ink at exact shade 2.0: reads against dark 1-bit backgrounds;
      // the re-latch gives color targets the exact matWhite palette entry.
      ctx.mat = TD_MATERIAL_WHITE;
      target.setMaterial(ctx);
      if (cut) outlineCutLoop(target, of, loopStart, loopCount, 2.0f);
      else outlineLoop(target, of, loopStart, loopCount, 2.0f);
    } else if (mode_ == TD_WIREFRAME) {
      if (cut) outlineCutLoop(target, of, loopStart, loopCount, 2.0f);
      else outlineLoop(target, of, loopStart, loopCount, 2.0f);
    }
  }

  // TD_OUTLINE ink pass, after every fill has landed: each drawn face's
  // classified edges, depth-tested per pixel against the nearest fill, so no
  // fill lands on a line after it is drawn and no hidden line surfaces.
  if (outlineMode) {
    for (uint32_t i = 0; i < nRec; ++i) {
      const DrawRec &r = rec_[i];
      const ObjFrame &of = objs_[r.obj];
      if (!of.ink) continue;  // it filled; it inks nothing
      TD_MaterialCtx ctx;
      ctx.mat = TD_MATERIAL_WHITE;
      ctx.mode = mode_;
      ctx.baseColor = of.baseColor;
      ctx.objectIdx = r.obj;
      ctx.faceIdx = r.face;
      target.setMaterial(ctx);
      if (crossed && faceZ_[of.faceBase + r.face] < 0.0f)  // cut by the near plane
        outlineClassifiedCutLoop(target, of, r.face);
      else
        outlineClassifiedLoop(target, of, r.face);
    }
  }

  lastDrawn_ = nRec;
}

// the sort keys of kept object oi's faces, into faceZ_: mean view depth over
// each face's original polygon loop (true faces sort; fan diagonals never
// skew the key). a face with a loop vertex closer than nearSkip is keyed
// over its loop clipped at the near plane (cutKey), or skipped when none of
// it is in front or there is no plane to clip at. a non-finite mean (NaN
// vertex) degrades to a skipped face instead of poisoning the sort. a face
// cut by the plane is marked (TD_CUT_MARK) for the cut pass after the
// record loop, and sets `crossed`.
void TD_Renderer::faceKeys(uint16_t oi, bool clipOn, float nearZ, bool &crossed) {
  const ObjFrame &of = objs_[oi];
  const TD_Mesh &msh = *of.mesh;
  const uint32_t vertBase = of.vertBase, faceBase = of.faceBase;
  for (uint16_t f = 0; f < msh.nfaces; ++f) {
    uint16_t loopStart = msh.faces[f][2], loopCount = msh.faces[f][3];
    float zsum = 0.0f;
    bool skip = false;
    for (uint16_t k = 0; k < loopCount; ++k) {
      float z = sz_[vertBase + msh.faceVerts[loopStart + k]];
      if (z < nearZ) {
        skip = true;
        break;
      }
      zsum += z;
    }
    float fz = -1e30f;
    if (!skip) {
      fz = zsum / (float)loopCount;
      if (!isfinite(fz)) {
        fz = -1e30f;
        skip = true;
      }
    } else if (clipOn) {
      fz = cutKey(msh, vertBase, loopStart, loopCount);
      skip = fz <= -1e29f;
      if (!skip) {
        fz = TD_CUT_MARK;
        crossed = true;
      }
    }
    if (skip) ++lastSkipped_;
    faceZ_[faceBase + f] = fz;
  }
}

// one plain TD_OUTLINE frame (drawFrame says which frames are plain), with
// no draw record, no sort key and no sort. every fill is dark and keeps
// only the nearest depth of each pixel (and that fill's line group), and
// every line is lit where the depths let it through, so the faces' order
// changes no pixel: each object's faces are classified and its front faces
// filled, in mesh order, then each object's front faces inked. the ink
// works out a face's key itself, and only for a face with an edge that
// inks. one thing does follow the order: where two fills of different line
// groups are exactly as near at a pixel, the first drawn keeps it.
void TD_Renderer::drawOutlinePlain(TD_RenderTarget &target, uint16_t nKept) {
  const uint32_t npix = (uint32_t)tw_ * (uint32_t)th_;
  for (uint32_t i = 0; i < npix; ++i) depth_[i] = FLT_MAX;
  groupsOn_ = false;
  for (uint16_t oi = 0; oi < nKept; ++oi) groupsOn_ = groupsOn_ || objs_[oi].group != 0;
  if (groupsOn_)
    for (uint32_t i = 0; i < npix; ++i) groups_[i] = 0;
  depthTestOn_ = false;
  groupsStamp_ = false;
  celSpanOn_ = false;

  uint32_t nDrawn = 0;
  depthOn_ = true;
  depthFlat_ = 0.0f;
  for (uint16_t oi = 0; oi < nKept; ++oi) {
    const ObjFrame &of = objs_[oi];
    const TD_Mesh &msh = *of.mesh;
    const uint32_t vb = of.vertBase, fb = of.faceBase;
    depthGroup_ = of.group;
    for (uint16_t f = 0; f < msh.nfaces; ++f) {
      const uint16_t triStart = msh.faces[f][0], triCount = msh.faces[f][1];
      bool anyFront = false;
      for (uint16_t t = triStart; t < triStart + triCount && !anyFront; ++t) {
        uint16_t a = msh.tris[t][0], b = msh.tris[t][1], c = msh.tris[t][2];
        float ax = sx_[vb + a], ay = sy_[vb + a];
        float cross =
            (sx_[vb + b] - ax) * (sy_[vb + c] - ay) - (sy_[vb + b] - ay) * (sx_[vb + c] - ax);
        anyFront = cullSign_ * cross > 0.0f;
      }
      faceFront_[fb + f] = anyFront ? TD_FACING_FRONT : TD_FACING_BACK;
      if (!anyFront) continue;
      ++nDrawn;
      TD_MaterialCtx ctx;
      ctx.mat = (uint8_t)TD_MATERIAL_BLACK;
      ctx.mode = mode_;
      ctx.baseColor = of.baseColor;
      ctx.objectIdx = oi;
      ctx.faceIdx = f;
      target.setMaterial(ctx);
      for (uint16_t t = triStart; t < triStart + triCount; ++t) {
        uint16_t a = msh.tris[t][0], b = msh.tris[t][1], c = msh.tris[t][2];
        fillTri(target, sx_[vb + a], sy_[vb + a], sz_[vb + a], sx_[vb + b], sy_[vb + b],
                sz_[vb + b], sx_[vb + c], sy_[vb + c], sz_[vb + c]);
      }
    }
  }
  depthOn_ = false;

  inkKeys_ = false;  // faceZ_ holds no key this frame
  for (uint16_t oi = 0; oi < nKept; ++oi) {
    const ObjFrame &of = objs_[oi];
    if (!of.ink) continue;  // it filled; it inks nothing
    const TD_Mesh &msh = *of.mesh;
    const uint32_t fb = of.faceBase;
    for (uint16_t f = 0; f < msh.nfaces; ++f) {
      if (faceFront_[fb + f] != TD_FACING_FRONT) continue;
      TD_MaterialCtx ctx;
      ctx.mat = TD_MATERIAL_WHITE;
      ctx.mode = mode_;
      ctx.baseColor = of.baseColor;
      ctx.objectIdx = oi;
      ctx.faceIdx = f;
      target.setMaterial(ctx);
      outlineClassifiedLoop(target, of, f);
    }
  }
  inkKeys_ = true;

  lastDrawn_ = nDrawn;
}

// the painter sort's order over DrawRec: whether a is drawn before b.
//   1. grp ascending   — all body faces (0) before all decals (1)
//   2. z descending    — far first within a group
//   3. obj ascending   — tie-break: instances of one mesh tie exactly
//   4. face ascending  — tie-break: coplanar faces within one object
// the trailing tie-breaks leave no two records equal, so an unstable sort
// yields one permutation, whatever the library's, and the sorted output is
// a pure function of the input. no record's z is NaN (a face whose mean
// depth is not finite gets none), so the order is the strict weak one
// std::sort needs.
bool TD_Renderer::farFirst(const DrawRec &a, const DrawRec &b) {
  if (a.grp != b.grp) return a.grp < b.grp;
  if (a.z > b.z) return true;
  if (a.z < b.z) return false;
  if (a.obj != b.obj) return a.obj < b.obj;
  return a.face < b.face;
}

// the cel quantizers. one expression family: td_celBand classifies by
// comparing against the same td_celThresh values celFillSpan solves span
// crossings at, so classification and boundary placement cannot disagree.

float td_celThresh(int k, float ambient, uint8_t bands) {
  return ambient + (1.0f - ambient) * (((float)k + 0.5f) / (float)(bands - 1));
}

int td_celBand(float shade, float ambient, uint8_t bands) {
  // bands <= TD_CEL_MAX_BANDS, so this is at most 7 comparisons.
  int b = 0;
  for (int k = 0; k <= (int)bands - 2; ++k)
    if (shade > td_celThresh(k, ambient, bands)) b = k + 1;  // NaN: all false -> 0
  return b;
}

float td_celLevel(int band, float ambient, uint8_t bands) {
  // endpoint exactness by branch, not arithmetic: ambient + (1 - ambient)
  // is not reliably 1.0f in float.
  if (band <= 0) return ambient;            // bottom band: exactly the shade floor
  if (band >= (int)bands - 1) return 1.0f;  // top band: exactly saturated
  return ambient + (1.0f - ambient) * ((float)band / (float)(bands - 1));
}

// scanline fill sampling pixel centers, half-open on the right/bottom:
// adjacent triangles sharing an edge neither crack nor double-draw. each
// vertex carries its own shade (its view depth under the outline fill, 1/z
// under the outline depth test);
// edges and spans interpolate it (Gouraud, screen-linear). the row bounds
// are clamped in float space before the int conversion so extreme
// projections cannot overflow the cast; in-range values convert identically
// to the unclamped expression.
void TD_Renderer::fillTri(TD_RenderTarget &t, float x0, float y0, float s0, float x1, float y1,
                          float s1, float x2, float y2, float s2) {
  float tx, ty, ts;
  if (y0 > y1) {
    tx = x0; x0 = x1; x1 = tx;
    ty = y0; y0 = y1; y1 = ty;
    ts = s0; s0 = s1; s1 = ts;
  }
  if (y1 > y2) {
    tx = x1; x1 = x2; x2 = tx;
    ty = y1; y1 = y2; y2 = ty;
    ts = s1; s1 = s2; s2 = ts;
  }
  if (y0 > y1) {
    tx = x0; x0 = x1; x1 = tx;
    ty = y0; y0 = y1; y1 = ty;
    ts = s0; s0 = s1; s1 = ts;
  }
  if (!(y2 - y0 >= 1e-6f)) return;  // degenerate or non-finite

  float fys = ceilf(y0 - 0.5f);  // first row whose center >= y0
  float fye = ceilf(y2 - 0.5f);  // one past the last row whose center < y2
  if (fys < 0.0f) fys = 0.0f;
  if (fys > (float)th_) fys = (float)th_;
  if (fye < 0.0f) fye = 0.0f;
  if (fye > (float)th_) fye = (float)th_;
  int ys = (int)fys;
  int ye = (int)fye - 1;
  if (ye < ys) return;  // no row's center between its top and its bottom

  // no column's center between its leftmost and rightmost corner either: no
  // span of it would hold a pixel. a span's pixels are the centers from
  // ceil(xl - 0.5) up to ceil(xr - 0.5), and its ends lie within 4e-4 px of
  // the corners' span (TD_NARROW_REACH): the test allows a thousandth of a
  // pixel past each corner. corners further out, or not finite, are not
  // tested.
  float xlo = x0 < x1 ? x0 : x1, xhi = x0 < x1 ? x1 : x0;
  if (x2 < xlo) xlo = x2;
  if (x2 > xhi) xhi = x2;
  if (xlo >= -TD_NARROW_REACH && xhi <= TD_NARROW_REACH &&
      ceilf(xlo - 0.501f) >= ceilf(xhi - 0.499f))
    return;

  for (int y = ys; y <= ye; ++y) {
    float yc = y + 0.5f;
    if (yc < y0 || yc >= y2) continue;  // numeric safety at the seams
    float ta = (yc - y0) / (y2 - y0);   // long edge v0->v2
    float xa = x0 + (x2 - x0) * ta;
    float sa = s0 + (s2 - s0) * ta;
    float xb, sb;
    if (yc < y1) {
      float d = y1 - y0;
      float tb = d > 1e-6f ? (yc - y0) / d : 1.0f;
      xb = x0 + (x1 - x0) * tb;
      sb = s0 + (s1 - s0) * tb;
    } else {
      float d = y2 - y1;
      float tb = d > 1e-6f ? (yc - y1) / d : 0.0f;
      xb = x1 + (x2 - x1) * tb;
      sb = s1 + (s2 - s1) * tb;
    }
    if (xa > xb) {
      float tmp = xa; xa = xb; xb = tmp;
      tmp = sa; sa = sb; sb = tmp;
    }
    if (depthOn_ && depthTestOn_) depthTestFillSpan(t, y, xa, xb, sa, sb);
    else if (depthOn_) depthFillSpan(t, y, xa, xb, sa, sb);
    else if (celSpanOn_) celFillSpan(t, y, xa, xb, sa, sb);
    else fillSpan(t, y, xa, xb, sa, sb);
  }
}

// one Gouraud span. the span is clipped to the viewport here, by
// construction — it arrives at the target already in-bounds, so target hot
// loops carry no bounds checks. the seam is crossed exactly once; the target
// evaluates shade(x) = sl + (x + 0.5f - xl) * slope, and a degenerate width
// forces slope 0 so equal endpoints stay exact (flat-lit faces, solid fills,
// and ambient-1.0 silhouettes must saturate).
void TD_Renderer::fillSpan(TD_RenderTarget &t, int y, float xl, float xr, float sl, float sr) {
  if (!(xl <= xr)) return;        // non-finite guard; callers pass xl <= xr
  float fxs = ceilf(xl - 0.5f);   // first pixel whose center >= xl
  float fxe = ceilf(xr - 0.5f);   // one past the last pixel whose center < xr
  if (fxs < 0.0f) fxs = 0.0f;
  if (fxs > (float)tw_) fxs = (float)tw_;
  if (fxe < 0.0f) fxe = 0.0f;
  if (fxe > (float)tw_) fxe = (float)tw_;
  int xs = (int)fxs;
  int xe = (int)fxe - 1;
  if (xe < xs) return;
  float w = xr - xl;
  float slope = w > 1e-6f ? (sr - sl) / w : 0.0f;
  t.plotShadeSpan((int16_t)y, (int16_t)xs, (int16_t)xe, xl, sl, slope);
}

// the outline fill's span: fillSpan's exact pixel selection, each pixel
// keeping the nearer of its stored depth and this span's interpolated view
// depth, then the flat background shade through the ordinary span path
// (a dark one not painted under setOutlinePaint(false)).
void TD_Renderer::depthFillSpan(TD_RenderTarget &t, int y, float xl, float xr, float zl,
                                float zr) {
  if (!(xl <= xr)) return;
  float fxs = ceilf(xl - 0.5f);
  float fxe = ceilf(xr - 0.5f);
  if (fxs < 0.0f) fxs = 0.0f;
  if (fxs > (float)tw_) fxs = (float)tw_;
  if (fxe < 0.0f) fxe = 0.0f;
  if (fxe > (float)tw_) fxe = (float)tw_;
  int xs = (int)fxs;
  int xe = (int)fxe - 1;
  if (xe < xs) return;
  float w = xr - xl;
  float slope = w > 1e-6f ? (zr - zl) / w : 0.0f;
  float *row = depth_ + (uint32_t)y * (uint32_t)tw_;
  if (groupsOn_) {
    uint8_t *grow = groups_ + (uint32_t)y * (uint32_t)tw_;
    for (int x = xs; x <= xe; ++x) {
      float z = zl + ((float)x + 0.5f - xl) * slope;
      if (z < row[x]) {
        row[x] = z;
        grow[x] = depthGroup_;
      }
    }
  } else {
    for (int x = xs; x <= xe; ++x) {
      float z = zl + ((float)x + 0.5f - xl) * slope;
      if (z < row[x]) row[x] = z;
    }
  }
  if (outlinePaint_ || depthFlat_ != 0.0f) fillSpan(t, y, xl, xr, depthFlat_, depthFlat_);
}

// the outline fill's span under the depth test: fillSpan's exact pixel
// selection, each pixel's interpolated 1/z tested against the stored one. a
// pixel passes if it is nearer, or tied within TD_OUTLINE_DEPTH_TIE of the
// stored depth (the later draw wins a tie); a passing pixel stores its
// depth (and, while groupsStamp_, its group) and is painted, a failing one
// is left untouched. each maximal run of passing pixels crosses the seam
// once at the flat shade with slope 0, from the span's own left edge; a
// span that passes whole makes exactly fillSpan's call.
void TD_Renderer::depthTestFillSpan(TD_RenderTarget &t, int y, float xl, float xr, float wl,
                                    float wr) {
  if (!(xl <= xr)) return;
  float fxs = ceilf(xl - 0.5f);
  float fxe = ceilf(xr - 0.5f);
  if (fxs < 0.0f) fxs = 0.0f;
  if (fxs > (float)tw_) fxs = (float)tw_;
  if (fxe < 0.0f) fxe = 0.0f;
  if (fxe > (float)tw_) fxe = (float)tw_;
  int xs = (int)fxs;
  int xe = (int)fxe - 1;
  if (xe < xs) return;
  float w = xr - xl;
  float slope = w > 1e-6f ? (wr - wl) / w : 0.0f;
  const float tie = 1.0f + TD_OUTLINE_DEPTH_TIE;
  float *row = depth_ + (uint32_t)y * (uint32_t)tw_;
  uint8_t *grow = groupsStamp_ ? groups_ + (uint32_t)y * (uint32_t)tw_ : nullptr;
  int run = -1;     // first pixel of the open run, -1 for none
  bool cut = false;  // some pixel failed
  for (int x = xs; x <= xe; ++x) {
    float d = wl + ((float)x + 0.5f - xl) * slope;
    if (d * tie >= row[x]) {
      row[x] = d;
      if (grow) grow[x] = depthGroup_;
      if (run < 0) run = x;
    } else {
      cut = true;
      if (run >= 0) {
        t.plotShadeSpan((int16_t)y, (int16_t)run, (int16_t)(x - 1), xl, depthFlat_, 0.0f);
        run = -1;
      }
    }
  }
  if (!cut) fillSpan(t, y, xl, xr, depthFlat_, depthFlat_);
  else if (run >= 0) t.plotShadeSpan((int16_t)y, (int16_t)run, (int16_t)xe, xl, depthFlat_, 0.0f);
}

// split one gouraud span at cel band-threshold crossings into flat
// sub-spans, each re-emitted through fillSpan with equal endpoint shades so
// the pinned slope expression yields exactly +0.0f and every target receives
// the exact band level. span shade is screen-linear, so crossings solve
// analytically in x; the monotone clamp makes the sub-spans a crack-free,
// overlap-free partition of [xl, xr]. endpoints arrive unclamped (fillSpan
// clips), so g can overflow on near-skip-grazing geometry — the isfinite
// guard degrades those spans to one flat fill at the left band's level,
// keeping coverage a write.
void TD_Renderer::celFillSpan(TD_RenderTarget &t, int y, float xl, float xr, float sl,
                              float sr) {
  const float a = celAmbient_;
  const uint8_t n = celBands_;
  int bl = td_celBand(sl, a, n), br = td_celBand(sr, a, n);
  if (bl == br) {
    float lv = td_celLevel(bl, a, n);
    fillSpan(t, y, xl, xr, lv, lv);
    return;
  }
  const float g = (xr - xl) / (sr - sl);  // pixels per unit shade; bl != br => sr != sl
  if (!isfinite(g)) {
    float lv = td_celLevel(bl, a, n);
    fillSpan(t, y, xl, xr, lv, lv);
    return;
  }
  const int d = br > bl ? 1 : -1;
  float x0 = xl;
  for (int b = bl; b != br; b += d) {
    int k = d > 0 ? b : b - 1;  // threshold index between bands b and b+d
    float thr = td_celThresh(k, a, n);
    float xc = xl + (thr - sl) * g;
    if (xc < x0) xc = x0;  // monotone partition
    if (xc > xr) xc = xr;
    float lv = td_celLevel(b, a, n);
    fillSpan(t, y, x0, xc, lv, lv);
    x0 = xc;
  }
  float lv = td_celLevel(br, a, n);
  fillSpan(t, y, x0, xr, lv, lv);
}

// Bresenham line through the per-pixel seam. endpoints snap with floorf so
// outlines register with the fill's pixel-center sampling. the float
// endpoints are clipped parametrically to the guard band before any integer
// conversion: near-skip-grazing geometry can project to millions of pixels
// off-screen, which is undefined float->int behavior and an unbounded walk
// if left unclamped. the clip keeps the drawn pixels collinear with the
// true segment (per-axis clamping would bend the visible portion); in-band
// endpoints pass through untouched, and the viewport lies strictly inside
// the band, so nothing visible is ever lost. the per-pixel bounds funnel
// here is the one per-pixel check left in the pipeline (spans are clipped
// by construction).
// Liang-Barsky against the guard band: tightens [t0, t1] along the segment
// from (x0, y0) with direction (dxf, dyf); p is the segment's speed toward
// each band edge, q the start point's signed clearance. false when the
// segment never enters the band.
static bool clipToBand(float x0, float y0, float dxf, float dyf, float bx, float by, float &t0,
                       float &t1) {
  const float p[4] = {-dxf, dxf, -dyf, dyf};
  const float q[4] = {x0 + bx, bx - x0, y0 + by, by - y0};
  for (int k = 0; k < 4; ++k) {
    if (p[k] == 0.0f) {
      if (q[k] < 0.0f) return false;  // parallel to this edge and fully outside
      continue;
    }
    float r = q[k] / p[k];
    if (p[k] < 0.0f) {
      if (r > t0) t0 = r;  // entering the band
    } else {
      if (r < t1) t1 = r;  // leaving the band
    }
  }
  return t0 <= t1;
}

// the clip puts an endpoint on the band only to within float rounding of
// the segment's length: past about 2^24 px (found by test) that rounding
// leaves it more than a pixel outside, and further out past the int range,
// where the conversion below is undefined and the walk runs for billions of
// steps. such an endpoint is held a pixel outside the band, which keeps
// every endpoint the clip places to within a pixel as it is.
static inline void holdToBand(float &v, float band) {
  const float lim = band + 1.0f;
  if (v > lim) v = lim;
  else if (v < -lim) v = -lim;
}

void TD_Renderer::drawLineShade(TD_RenderTarget &t, float x0, float y0, float x1, float y1,
                                float shade) {
  if (!(isfinite(x0) && isfinite(y0) && isfinite(x1) && isfinite(y1))) return;
  const float bx = (float)TD_GUARD_BAND * (float)tw_;
  const float by = (float)TD_GUARD_BAND * (float)th_;
  const float dxf = x1 - x0, dyf = y1 - y0;
  if (!(isfinite(dxf) && isfinite(dyf))) return;  // a span past FLT_MAX: the clip would give NaN
  float t0 = 0.0f, t1 = 1.0f;
  if (!clipToBand(x0, y0, dxf, dyf, bx, by, t0, t1)) return;
  if (t1 < 1.0f) {      // clip the far endpoint first: it derives from x0/y0
    x1 = x0 + t1 * dxf;
    y1 = y0 + t1 * dyf;
  }
  if (t0 > 0.0f) {
    x0 = x0 + t0 * dxf;
    y0 = y0 + t0 * dyf;
  }
  holdToBand(x0, bx);
  holdToBand(y0, by);
  holdToBand(x1, bx);
  holdToBand(y1, by);

  int ix0 = (int)floorf(x0), iy0 = (int)floorf(y0);
  int ix1 = (int)floorf(x1), iy1 = (int)floorf(y1);
  int dx = abs(ix1 - ix0), sx = ix0 < ix1 ? 1 : -1;
  int dy = -abs(iy1 - iy0), sy = iy0 < iy1 ? 1 : -1;
  int err = dx + dy;
  for (;;) {
    if ((unsigned)ix0 < (unsigned)tw_ && (unsigned)iy0 < (unsigned)th_)
      t.plotShade((int16_t)ix0, (int16_t)iy0, shade);
    if (ix0 == ix1 && iy0 == iy1) break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      ix0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      iy0 += sy;
    }
  }
}

// the outline ink pixel test: the edge's depth against the nearest fill at
// the pixel or at one of its four neighbors, within tol. a line and the
// pixel-center fills around it disagree by up to about a pixel, and on a
// fine mesh the pixel center can belong to a face several facets in, so
// the test looks one pixel across the line too: at a silhouette that
// neighbor is uncovered (FLT_MAX, always passes), across a crease it is
// the face on the other side at about the same depth. a hidden line's
// pixels and their neighbors all sit under the occluder, except within one
// pixel of the occluder's own contour. a line in a line group never passes
// on a fill of its own group: only the background or a fill outside the
// group can let it through, so the group draws only its union's contour.
static inline bool inkPass(const float *depth, const uint8_t *groups, uint32_t i, float z,
                           float tol, uint8_t group) {
  if (group != 0 && groups[i] == group) return false;
  return z <= depth[i] + tol;
}
// the same test against the outline depth test's buffer, which holds 1/z:
// the stored depth is taken back to view depth, and an empty pixel (0)
// always passes.
static inline bool inkPassW(const float *depth, const uint8_t *groups, uint32_t i, float z,
                            float tol, uint8_t group) {
  if (group != 0 && groups[i] == group) return false;
  const float w = depth[i];
  if (w == 0.0f) return true;
  return z <= 1.0f / w + tol;
}
typedef bool (*TD_InkPassFn)(const float *, const uint8_t *, uint32_t, float, float, uint8_t);
template <TD_InkPassFn Pass>
static inline bool inkVisible(const float *depth, const uint8_t *groups, int tw, int th, int x,
                              int y, float z, float tol, uint8_t group) {
  const uint32_t i = (uint32_t)y * (uint32_t)tw + (uint32_t)x;
  if (Pass(depth, groups, i, z, tol, group)) return true;
  if (x > 0 && Pass(depth, groups, i - 1, z, tol, group)) return true;
  if (x + 1 < tw && Pass(depth, groups, i + 1, z, tol, group)) return true;
  if (y > 0 && Pass(depth, groups, i - (uint32_t)tw, z, tol, group)) return true;
  if (y + 1 < th && Pass(depth, groups, i + (uint32_t)tw, z, tol, group)) return true;
  if (group == 0) return false;
  // a grouped line can't lean on its own fill, and a fill can reach a pixel
  // past its silhouette line (every fan triangle of a face fills), so where
  // the line steps, the way out to the background may be only diagonal.
  if (x > 0 && y > 0 && Pass(depth, groups, i - (uint32_t)tw - 1, z, tol, group)) return true;
  if (x + 1 < tw && y > 0 && Pass(depth, groups, i - (uint32_t)tw + 1, z, tol, group)) return true;
  if (x > 0 && y + 1 < th && Pass(depth, groups, i + (uint32_t)tw - 1, z, tol, group)) return true;
  if (x + 1 < tw && y + 1 < th && Pass(depth, groups, i + (uint32_t)tw + 1, z, tol, group)) return true;
  return false;
}

// one ink pixel under the outline depth test, w the line's 1/z there: the
// pixel test runs in view depth against the stored 1/z, and a plotted pixel
// records the line's depth, kept if nearer than what is stored, so a fill
// drawn later behind the line leaves it be. the depth recorded is the far
// end of the line's own tolerance: the walk's pixels sit up to about a
// pixel off the true edge, so the line's depth there is that far off its
// surface's, and a later layer coplanar with that surface must still tie.
void TD_Renderer::inkDepthTested(TD_RenderTarget &t, int x, int y, float w, float tol,
                                 uint8_t group) {
  const float z = 1.0f / w;
  if (!inkVisible<inkPassW>(depth_, groups_, tw_, th_, x, y, z, tol, group)) return;
  t.plotShade((int16_t)x, (int16_t)y, 2.0f);
  const float wr = 1.0f / (z + tol);
  float &d = depth_[(uint32_t)y * (uint32_t)tw_ + (uint32_t)x];
  if (wr > d) d = wr;
}

// the outline ink line: drawLineShade's clip and walk with view depth
// interpolated along the segment (1/z under the outline depth test, the
// same clip and steps carrying it), each pixel plotted at 2.0 only where
// inkVisible passes it.
void TD_Renderer::drawLineDepth(TD_RenderTarget &t, float x0, float y0, float z0, float x1,
                                float y1, float z1, float tol, uint8_t group) {
  if (!(isfinite(x0) && isfinite(y0) && isfinite(x1) && isfinite(y1))) return;
  const float bx = (float)TD_GUARD_BAND * (float)tw_;
  const float by = (float)TD_GUARD_BAND * (float)th_;
  // a line with both ends inside the band is left as it is by the clip
  // (every entering ratio at most 0, every leaving one at least 1) and by
  // the hold, so neither is run; its ends are small enough to floor by an
  // integer conversion.
  const bool inBand = x0 >= -bx && x0 <= bx && x1 >= -bx && x1 <= bx && y0 >= -by && y0 <= by &&
                      y1 >= -by && y1 <= by;
  int ix0, iy0, ix1, iy1;
  if (inBand) {
    ix0 = (int)x0, iy0 = (int)y0, ix1 = (int)x1, iy1 = (int)y1;
    if ((float)ix0 > x0) --ix0;
    if ((float)iy0 > y0) --iy0;
    if ((float)ix1 > x1) --ix1;
    if ((float)iy1 > y1) --iy1;
  } else {
    const float dxf = x1 - x0, dyf = y1 - y0, dzf = z1 - z0;
    if (!(isfinite(dxf) && isfinite(dyf))) return;  // as in drawLineShade
    float t0 = 0.0f, t1 = 1.0f;
    if (!clipToBand(x0, y0, dxf, dyf, bx, by, t0, t1)) return;
    if (t1 < 1.0f) {
      x1 = x0 + t1 * dxf;
      y1 = y0 + t1 * dyf;
      z1 = z0 + t1 * dzf;
    }
    if (t0 > 0.0f) {
      x0 = x0 + t0 * dxf;
      y0 = y0 + t0 * dyf;
      z0 = z0 + t0 * dzf;
    }
    holdToBand(x0, bx);
    holdToBand(y0, by);
    holdToBand(x1, bx);
    holdToBand(y1, by);
    ix0 = (int)floorf(x0), iy0 = (int)floorf(y0);
    ix1 = (int)floorf(x1), iy1 = (int)floorf(y1);
  }
  int dx = abs(ix1 - ix0), sx = ix0 < ix1 ? 1 : -1;
  int dy = -abs(iy1 - iy0), sy = iy0 < iy1 ? 1 : -1;
  int err = dx + dy;
  // the walk advances its major axis once per iteration, so depth steps by
  // the segment's depth span over that many iterations.
  const int steps = dx > -dy ? dx : -dy;
  const float zstep = steps > 0 ? (z1 - z0) / (float)steps : 0.0f;
  float z = z0;
  for (;;) {
    if (depthTestOn_) {
      if ((unsigned)ix0 < (unsigned)tw_ && (unsigned)iy0 < (unsigned)th_)
        inkDepthTested(t, ix0, iy0, z, tol, groupsOn_ ? group : (uint8_t)0);
    } else if ((unsigned)ix0 < (unsigned)tw_ && (unsigned)iy0 < (unsigned)th_ &&
               inkVisible<inkPass>(depth_, groups_, tw_, th_, ix0, iy0, z, tol,
                                   groupsOn_ ? group : (uint8_t)0)) {
      t.plotShade((int16_t)ix0, (int16_t)iy0, 2.0f);
    }
    if (ix0 == ix1 && iy0 == iy1) break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      ix0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      iy0 += sy;
    }
    z += zstep;
  }
}

// outline a face's original polygon loop — true edges, never fan diagonals —
// through the shared vertex buffers at the object's offset.
void TD_Renderer::outlineLoop(TD_RenderTarget &t, const ObjFrame &of, uint16_t loopStart,
                              uint16_t loopCount, float shade) {
  const TD_Mesh &msh = *of.mesh;
  const uint32_t vb = of.vertBase;
  for (uint16_t k = 0; k < loopCount; ++k) {
    uint32_t i = vb + msh.faceVerts[loopStart + k];
    uint32_t j = vb + msh.faceVerts[loopStart + (uint16_t)((k + 1) % loopCount)];
    drawLineShade(t, sx_[i], sy_[i], sx_[j], sy_[j], shade);
  }
}

// whether a face's loop edge in `slot` inks: a crease or boundary edge
// (baked flags), or, for a front face, a silhouette edge, the face across it
// not known front-facing this frame.
static inline bool tdInks(const uint16_t *oppTab, const uint8_t *flagTab, const uint8_t *facing,
                          uint16_t slot, bool back) {
  if (flagTab[slot] != 0) return true;  // crease or boundary
  if (back) return false;
  const uint16_t opp = oppTab[slot];
  return opp == TD_EDGE_NONE || facing[opp] != TD_FACING_FRONT;
}

// the edge table for `mesh` the ink pass reads, baked or built: false when
// there is none (prepare builds them).
bool TD_Renderer::inkTables(const TD_Mesh &msh, const uint16_t *&oppTab,
                            const uint8_t *&flagTab) const {
  if (const TD_MeshEdges *baked = bakedEdges(msh)) {
    oppTab = baked->opp;
    flagTab = baked->flags;
    return true;
  }
  const TD_EdgeTable *tab = findEdgeTable(msh);
  if (!tab || tab->nloop != msh.faceVertCount) return false;
  oppTab = tab->opp;
  flagTab = tab->flags;
  return true;
}

// TD_OUTLINE's ink pass for one drawn face, run after every fill of the
// frame has landed: each loop edge of a front face draws at 2.0 iff it is a
// boundary edge, a crease edge (baked flags), or a silhouette edge — the
// face across it is not known front-facing this frame (a back neighbor, or
// UNKNOWN for a near-skipped one, which isn't drawn and so makes this edge
// the boundary of drawn geometry). every pixel is depth-tested against the
// frame's fills (inkVisible) with a tolerance scaled by the face's steepest
// depth slope per screen pixel, so a fill's pixel-center sampling around the
// line never hides it while a real occluder in front still does. a crease
// between two drawn faces draws once per face, idempotent at 2.0. back faces
// reach the draw loop only for a fill-less object: such a face draws its
// boundary and crease edges alone, since its silhouette edges draw from the
// front face across them; every other object's back-face edges are never
// visited.
void TD_Renderer::outlineClassifiedLoop(TD_RenderTarget &t, const ObjFrame &of, uint16_t face) {
  const TD_Mesh &msh = *of.mesh;
  // the tables of the mesh last inked stay in hand: one lookup an object
  if (inkMesh_ != &msh) {
    inkHave_ = inkTables(msh, inkOpp_, inkFlags_);
    inkMesh_ = &msh;
  }
  if (!inkHave_) return;
  const uint16_t *oppTab = inkOpp_;
  const uint8_t *flagTab = inkFlags_;
  const uint32_t vb = of.vertBase;
  const uint16_t loopStart = msh.faces[face][2], loopCount = msh.faces[face][3];
  const bool back = faceFront_[of.faceBase + face] == TD_FACING_BACK;
  // a face none of whose edges inks draws nothing: no slope, no tolerance
  bool any = false;
  for (uint16_t k = 0; k < loopCount && !any; ++k)
    any = tdInks(oppTab, flagTab, faceFront_ + of.faceBase, (uint16_t)(loopStart + k), back);
  if (!any) return;
  // its key: the frame's, or in a plain frame, which keys none, the same
  // mean worked out here
  float key;
  if (inkKeys_) {
    key = faceZ_[of.faceBase + face];
  } else {
    float zsum = 0.0f;
    for (uint16_t k = 0; k < loopCount; ++k) zsum += sz_[vb + msh.faceVerts[loopStart + k]];
    key = zsum / (float)loopCount;
  }
  float slope = 0.0f;
  for (uint16_t k = 0; k < loopCount; ++k) {
    uint32_t i = vb + msh.faceVerts[loopStart + k];
    uint32_t j = vb + msh.faceVerts[loopStart + (uint16_t)((k + 1) % loopCount)];
    float ex = sx_[j] - sx_[i], ey = sy_[j] - sy_[i];
    float len = sqrtf(ex * ex + ey * ey);
    if (len < 1.0f) len = 1.0f;  // a sub-pixel edge counts as one pixel wide
    float s = fabsf(sz_[j] - sz_[i]) / len;
    if (s > slope) slope = s;
  }
  // a flat face has no slope; the relative term absorbs interpolation noise
  const float tol = TD_OUTLINE_DEPTH_TOL_PX * slope + fabsf(key) * 1e-5f;
  for (uint16_t k = 0; k < loopCount; ++k) {
    const uint16_t slot = (uint16_t)(loopStart + k);
    if (!tdInks(oppTab, flagTab, faceFront_ + of.faceBase, slot, back)) continue;
    uint32_t i = vb + msh.faceVerts[slot];
    uint32_t j = vb + msh.faceVerts[loopStart + (uint16_t)((k + 1) % loopCount)];
    if (depthTestOn_) {
      drawLineDepth(t, sx_[i], sy_[i], 1.0f / sz_[i], sx_[j], sy_[j], 1.0f / sz_[j], tol,
                    of.group);
      continue;
    }
    drawLineDepth(t, sx_[i], sy_[i], sz_[i], sx_[j], sy_[j], sz_[j], tol, of.group);
  }
}

// ---- near-plane clipping ---------------------------------------------------
//
// a face whose loop crosses the near plane (its faceZ_ negated by the cut
// pass) is drawn cut at it: each of its triangles with a corner behind is
// clipped in view space and filled, each loop edge drawn for its part in
// front. a corner in front keeps the projection the transform gave it, so a
// cut face meets its neighbors as they are drawn; a point on the plane is
// found from its edge's corner in front toward the one behind, so every
// face and triangle sharing the edge finds the same point. a point on the plane projects as far past the target
// as its offset is over the near distance, so a cut polygon or line is also
// cut to the guard band before it is drawn, which keeps its coordinates
// small enough for the fill's and the walk's float steps.

// the sort key of a face whose loop crosses the near plane: its mean view
// depth over its loop clipped at the plane, the corners in front and, for
// each loop edge that crosses, its point on the plane. -1e30f, the skip
// sentinel, when no corner is in front, one is not finite, or the key is
// past 1e29 (negated, it would read as the sentinel).
float TD_Renderer::cutKey(const TD_Mesh &msh, uint32_t vb, uint16_t loopStart,
                          uint16_t loopCount) const {
  float zsum = 0.0f, all = 0.0f;
  uint32_t in = 0, n = 0;
  for (uint16_t k = 0; k < loopCount; ++k) {
    const float z = sz_[vb + msh.faceVerts[loopStart + k]];
    const float zn = sz_[vb + msh.faceVerts[loopStart + (uint16_t)((k + 1) % loopCount)]];
    all += z;
    const bool front = !(z < near_);
    if (front) {
      zsum += z;
      ++in;
      ++n;
    }
    if (front != !(zn < near_)) {
      zsum += near_;
      ++n;
    }
  }
  if (in == 0 || !isfinite(all)) return -1e30f;
  const float fz = zsum / (float)n;
  return fz < 1e29f ? fz : -1e30f;
}

// a mesh vertex in view space, by the transform's own expression; z is the
// one it stored.
TD_Vec3 TD_Renderer::viewVert(const ObjFrame &of, uint16_t v) const {
  const TD_Mat3 &M = of.M;
  const float vx = of.mesh->verts[v][0], vy = of.mesh->verts[v][1], vz = of.mesh->verts[v][2];
  const float wx = M.m[0] * vx + M.m[1] * vy + M.m[2] * vz;
  const float wy = M.m[3] * vx + M.m[4] * vy + M.m[5] * vz;
  return {wx + of.T.x, wy + of.T.y, sz_[of.vertBase + v]};
}

// whether a triangle faces the eye, from its corners in view space: the eye,
// at the origin, is on its front side where the triple product of its
// corners, times the cull sign, is negative. wherever every corner is in
// front this is the projected test, whose cross product is -focal^2 times
// the triple product over the corners' depths; it holds with a corner
// behind the eye too, where the projection does not.
bool TD_Renderer::viewFront(const ObjFrame &of, uint16_t a, uint16_t b, uint16_t c) const {
  const TD_Vec3 A = viewVert(of, a), B = viewVert(of, b), C = viewVert(of, c);
  return cullSign_ * tdDot(tdCross(tdSub(B, A), tdSub(C, A)), A) < 0.0f;
}

// the cut pass's any-front test for a face that crosses the near plane: a
// triangle with every corner in front by its projection, as the record
// loop tests any face's, one with a corner behind by viewFront.
bool TD_Renderer::cutFront(const ObjFrame &of, uint16_t triStart, uint16_t triCount) const {
  const TD_Mesh &msh = *of.mesh;
  const uint32_t vb = of.vertBase;
  for (uint16_t t = triStart; t < triStart + triCount; ++t) {
    uint16_t a = msh.tris[t][0], b = msh.tris[t][1], c = msh.tris[t][2];
    if (sz_[vb + a] < near_ || sz_[vb + b] < near_ || sz_[vb + c] < near_) {
      if (viewFront(of, a, b, c)) return true;
      continue;
    }
    float ax = sx_[vb + a], ay = sy_[vb + a];
    float cross =
        (sx_[vb + b] - ax) * (sy_[vb + c] - ay) - (sy_[vb + b] - ay) * (sx_[vb + c] - ax);
    if (cullSign_ * cross > 0.0f) return true;
  }
  return false;
}

// outlineLoop for a face that crosses the near plane: each edge's part in
// front of it (cutEdge).
void TD_Renderer::outlineCutLoop(TD_RenderTarget &t, const ObjFrame &of, uint16_t loopStart,
                                 uint16_t loopCount, float shade) {
  const TD_Mesh &msh = *of.mesh;
  for (uint16_t k = 0; k < loopCount; ++k) {
    TD_ClipVert p, q;
    if (cutEdge(of, msh.faceVerts[loopStart + k],
                msh.faceVerts[loopStart + (uint16_t)((k + 1) % loopCount)], p, q))
      drawLineShade(t, p.x, p.y, q.x, q.y, shade);
  }
}

// a corner in front of the plane, as the transform projected it, shade s.
void TD_Renderer::cornerAt(const ObjFrame &of, uint16_t v, float s, TD_ClipVert &p) const {
  const uint32_t g = of.vertBase + v;
  p.x = sx_[g];
  p.y = sy_[g];
  p.z = sz_[g];
  p.w = 1.0f / sz_[g];
  p.s = s;
}

// the point on the near plane of the edge from corner `in`, in front, to
// corner `out`, behind: found along the edge in view space from `in`, the
// shade with it, and projected as the transform projects.
void TD_Renderer::nearPoint(const ObjFrame &of, uint16_t in, uint16_t out, float sIn,
                            float sOut, TD_ClipVert &p) const {
  const TD_Vec3 I = viewVert(of, in), O = viewVert(of, out);
  const float t = (I.z - near_) / (I.z - O.z);
  const float px = I.x + (O.x - I.x) * t, py = I.y + (O.y - I.y) * t;
  p.x = pcx_ + focal_ * px / near_;  // multiply before divide
  p.y = pcy_ - focal_ * py / near_;
  p.z = near_;
  p.w = invNear_;
  p.s = sIn + (sOut - sIn) * t;
}

// a polygon edge's point on one edge of the guard band, where its `axis`
// coordinate (0 x, 1 y) is `edge`: found from the corner inside, the other
// coordinate, 1/z and the shade screen-linear, as the fill takes them, and
// the depth from 1/z.
static void tdBandPoint(const TD_ClipVert &in, const TD_ClipVert &out, int axis, float edge,
                        TD_ClipVert &p) {
  const float a0 = axis ? in.y : in.x, a1 = axis ? out.y : out.x;
  const float t = (edge - a0) / (a1 - a0);
  p.x = axis ? in.x + (out.x - in.x) * t : edge;
  p.y = axis ? edge : in.y + (out.y - in.y) * t;
  p.w = in.w + (out.w - in.w) * t;
  p.z = 1.0f / p.w;
  p.s = in.s + (out.s - in.s) * t;
}

// sutherland-hodgman of polygon `in` (n corners) against one edge of the
// guard band, keeping the part where sign * the axis coordinate is at most
// lim, into `out`; returns its corners.
static int tdBandEdge(const TD_ClipVert *in, int n, TD_ClipVert *out, int axis, float sign,
                      float lim) {
  int m = 0;
  for (int k = 0; k < n; ++k) {
    const TD_ClipVert &c = in[k], &d = in[k + 1 == n ? 0 : k + 1];
    const bool cIn = sign * (axis ? c.y : c.x) <= lim;
    const bool dIn = sign * (axis ? d.y : d.x) <= lim;
    if (cIn && m < TD_CLIP_CAP) out[m++] = c;
    if (cIn != dIn && m < TD_CLIP_CAP) {
      if (cIn) tdBandPoint(c, d, axis, sign * lim, out[m]);
      else tdBandPoint(d, c, axis, sign * lim, out[m]);
      ++m;
    }
  }
  return m;
}

// a triangle with a corner behind the near plane: sutherland-hodgman against
// the plane in view space (a triangle or a quad), then, when a corner lands
// past the guard band, against the band's four edges on screen, and what is
// left filled as a fan. the interpolant is the fill's own: 1/z under the
// outline depth test, view depth under the outline fill, else the shade,
// sa, sb and sc at the corners.
void TD_Renderer::fillCut(TD_RenderTarget &t, const ObjFrame &of, uint16_t a, uint16_t b,
                          uint16_t c, float sa, float sb, float sc) {
  TD_ClipVert p[TD_CLIP_CAP], q[TD_CLIP_CAP];
  const uint16_t v[3] = {a, b, c};
  const float sh[3] = {sa, sb, sc};
  int n = 0;
  for (int k = 0; k < 3; ++k) {
    const int l = k == 2 ? 0 : k + 1;
    const bool kIn = !(sz_[of.vertBase + v[k]] < near_);
    const bool lIn = !(sz_[of.vertBase + v[l]] < near_);
    const float sk = sh[k], sl = sh[l];
    if (kIn) cornerAt(of, v[k], sk, p[n++]);
    if (kIn != lIn) {
      if (kIn) nearPoint(of, v[k], v[l], sk, sl, p[n]);
      else nearPoint(of, v[l], v[k], sl, sk, p[n]);
      ++n;
    }
  }
  if (n < 3) return;
  const float bx = (float)TD_GUARD_BAND * (float)tw_;
  const float by = (float)TD_GUARD_BAND * (float)th_;
  bool inside = true;
  for (int k = 0; k < n; ++k)
    inside = inside && p[k].x >= -bx && p[k].x <= bx && p[k].y >= -by && p[k].y <= by;
  if (!inside) {
    n = tdBandEdge(p, n, q, 0, -1.0f, bx);
    n = tdBandEdge(q, n, p, 0, 1.0f, bx);
    n = tdBandEdge(p, n, q, 1, -1.0f, by);
    n = tdBandEdge(q, n, p, 1, 1.0f, by);
  }
  float val[TD_CLIP_CAP];
  for (int k = 0; k < n; ++k) val[k] = depthOn_ ? (depthTestOn_ ? p[k].w : p[k].z) : p[k].s;
  for (int k = 1; k + 1 < n; ++k)
    fillTri(t, p[0].x, p[0].y, val[0], p[k].x, p[k].y, val[k], p[k + 1].x, p[k + 1].y, val[k + 1]);
}

// outlineClassifiedLoop for a face that crosses the near plane: the same
// edges ink, each drawn, and its slope taken, for its part in front of the
// plane (cutEdge), its depth along it the line's own.
void TD_Renderer::outlineClassifiedCutLoop(TD_RenderTarget &t, const ObjFrame &of,
                                           uint16_t face) {
  const TD_Mesh &msh = *of.mesh;
  const uint16_t *oppTab;
  const uint8_t *flagTab;
  if (!inkTables(msh, oppTab, flagTab)) return;
  const uint16_t loopStart = msh.faces[face][2], loopCount = msh.faces[face][3];
  float slope = 0.0f;
  for (uint16_t k = 0; k < loopCount; ++k) {
    TD_ClipVert p, q;
    if (!cutEdge(of, msh.faceVerts[loopStart + k],
                 msh.faceVerts[loopStart + (uint16_t)((k + 1) % loopCount)], p, q))
      continue;
    float ex = q.x - p.x, ey = q.y - p.y;
    float len = sqrtf(ex * ex + ey * ey);
    if (len < 1.0f) len = 1.0f;
    float s = fabsf(q.z - p.z) / len;
    if (s > slope) slope = s;
  }
  const float tol = TD_OUTLINE_DEPTH_TOL_PX * slope + fabsf(faceZ_[of.faceBase + face]) * 1e-5f;
  const bool back = faceFront_[of.faceBase + face] == TD_FACING_BACK;
  for (uint16_t k = 0; k < loopCount; ++k) {
    const uint16_t slot = (uint16_t)(loopStart + k);
    if (!tdInks(oppTab, flagTab, faceFront_ + of.faceBase, slot, back)) continue;
    TD_ClipVert p, q;
    if (!cutEdge(of, msh.faceVerts[slot],
                 msh.faceVerts[loopStart + (uint16_t)((k + 1) % loopCount)], p, q))
      continue;
    if (depthTestOn_) drawLineDepth(t, p.x, p.y, p.w, q.x, q.y, q.w, tol, of.group);
    else drawLineDepth(t, p.x, p.y, p.z, q.x, q.y, q.z, tol, of.group);
  }
}

// the fill of a face that crosses the near plane, for the draw loop, its
// material latched: a triangle with every corner in front fills exactly as
// the draw loop fills it, one with a corner behind through fillCut. the
// outline fill fills every triangle; the other modes cull each by its
// projection or, with a corner behind, by viewFront, and shade its corners
// with the draw loop's own expression, repeated here so the loop itself
// stays as it is (the near suite pins the two together).
void TD_Renderer::fillCutFace(TD_RenderTarget &t, const TD_Scene &scene, const ObjFrame &of,
                              uint16_t face, uint8_t mat) {
  const TD_Mesh &msh = *of.mesh;
  const uint32_t vb = of.vertBase;
  const uint16_t triStart = msh.faces[face][0], triCount = msh.faces[face][1];
  const TD_Vec3 L = scene.light.direction();
  const float lightIntensity = scene.light.intensity();
  const TD_Light *extraLights = scene.firstExtraLight();
  const float ambient = scene.ambient();
  for (uint16_t tr = triStart; tr < triStart + triCount; ++tr) {
    uint16_t a = msh.tris[tr][0], b = msh.tris[tr][1], c = msh.tris[tr][2];
    const bool behind = sz_[vb + a] < near_ || sz_[vb + b] < near_ || sz_[vb + c] < near_;
    float ax = sx_[vb + a], ay = sy_[vb + a];
    float bx = sx_[vb + b], by = sy_[vb + b];
    float ccx = sx_[vb + c], ccy = sy_[vb + c];
    if (depthOn_) {
      if (behind) fillCut(t, of, a, b, c, 0.0f, 0.0f, 0.0f);
      else if (depthTestOn_)
        fillTri(t, ax, ay, 1.0f / sz_[vb + a], bx, by, 1.0f / sz_[vb + b], ccx, ccy,
                1.0f / sz_[vb + c]);
      else fillTri(t, ax, ay, sz_[vb + a], bx, by, sz_[vb + b], ccx, ccy, sz_[vb + c]);
      continue;
    }
    if (behind) {
      if (!viewFront(of, a, b, c)) continue;
    } else {
      float cross = (bx - ax) * (ccy - ay) - (by - ay) * (ccx - ax);
      if (cullSign_ * cross <= 0.0f) continue;
    }
    float sh[3] = {2.0f, 2.0f, 2.0f};
    if (mat == TD_MATERIAL_BLACK) {
      sh[0] = sh[1] = sh[2] = 0.0f;
    } else if ((mode_ == TD_SHADED || mode_ == TD_CEL) && mat == TD_MATERIAL_LIT) {
      const TD_Mat3 &N = of.N;
      for (int k = 0; k < 3; ++k) {
        const float *cn = msh.cnorms[3 * tr + k];
        float nx = N.m[0] * cn[0] + N.m[1] * cn[1] + N.m[2] * cn[2];
        float ny = N.m[3] * cn[0] + N.m[4] * cn[1] + N.m[5] * cn[2];
        float nz = N.m[6] * cn[0] + N.m[7] * cn[1] + N.m[8] * cn[2];
        float diff = nx * L.x + ny * L.y + nz * L.z;
        if (diff < 0.0f) diff = 0.0f;
        float lit = ambient + (1.0f - ambient) * diff * lightIntensity;
        for (const TD_Light *el = extraLights; el; el = el->next_) {
          float d = nx * el->dir_.x + ny * el->dir_.y + nz * el->dir_.z;
          if (d < 0.0f) d = 0.0f;
          lit += (1.0f - ambient) * d * el->intensity_;
        }
        sh[k] = lit > 1.0f ? 1.0f : lit;
      }
    }
    if (behind) fillCut(t, of, a, b, c, sh[0], sh[1], sh[2]);
    else fillTri(t, ax, ay, sh[0], bx, by, sh[1], ccx, ccy, sh[2]);
  }
}

// the part of loop edge i -> j (mesh-local corners) in front of the near
// plane, in p and q: false when none of it is, or none of it reaches the
// guard band. an edge wholly in front is i -> j as projected; one that
// crosses runs from its corner in front to its point on the plane, cut to
// the band (the depth at a cut end exact, 1/z being screen-linear), so the
// walk starts at its own corner and its depth along it is the line's own.
bool TD_Renderer::cutEdge(const ObjFrame &of, uint16_t i, uint16_t j, TD_ClipVert &p,
                          TD_ClipVert &q) const {
  const bool iIn = !(sz_[of.vertBase + i] < near_), jIn = !(sz_[of.vertBase + j] < near_);
  if (iIn && jIn) {
    cornerAt(of, i, 0.0f, p);
    cornerAt(of, j, 0.0f, q);
    return true;
  }
  if (!iIn && !jIn) return false;
  const uint16_t in = iIn ? i : j, out = iIn ? j : i;
  cornerAt(of, in, 0.0f, p);
  nearPoint(of, in, out, 0.0f, 0.0f, q);
  const float bx = (float)TD_GUARD_BAND * (float)tw_;
  const float by = (float)TD_GUARD_BAND * (float)th_;
  const float dxf = q.x - p.x, dyf = q.y - p.y, dwf = q.w - p.w;
  if (!(isfinite(p.x) && isfinite(p.y) && isfinite(dxf) && isfinite(dyf))) return false;
  float t0 = 0.0f, t1 = 1.0f;
  if (!clipToBand(p.x, p.y, dxf, dyf, bx, by, t0, t1)) return false;
  if (t1 < 1.0f) {  // the far end first: it derives from p
    q.x = p.x + t1 * dxf;
    q.y = p.y + t1 * dyf;
    q.w = p.w + t1 * dwf;
    q.z = 1.0f / q.w;
  }
  if (t0 > 0.0f) {
    p.x = p.x + t0 * dxf;
    p.y = p.y + t0 * dyf;
    p.w = p.w + t0 * dwf;
    p.z = 1.0f / p.w;
  }
  return true;
}
