//
// RT64
//
// RT64_COPLANAR_OVERLAYS: a game can lay a second opaque layer over a surface from the same corners, triangulated
// another way (Excitebike 64's track walls, a texture over another). Where the layers meet, their depths differ only by
// how each triangle rounds them, so the strict depth test lets the first layer through the second in a fine hatch that
// crawls as the camera moves, over many pixels at a high resolution. The console's test is as strict inside a pixel both
// cover (ParaLLEl-RDP's depth_test.h), but at its own resolution.
//
// A call with a triangle that shares a corner with one an earlier opaque call that wrote depth drew, and lies over it (a
// point inside it, its middle or one nearer a corner, is inside the earlier one), is drawn nearer by a render pixel of
// its steepest triangle's depth slope, on top of what the call it lies over was drawn nearer by, so that a third layer
// covers the second as well. Nothing it draws moves more than about a render pixel against anything else. A triangle the
// earlier call drew itself, the same three corners, isn't one: drawn again it has the same depths at every pixel, so the
// strict test hides it everywhere, on the console too, and a game can draw one that way that it means not to show.
//
// A call can lay its own triangles over each other the same way (Excitebike 64's brick walls: a quad drawn with both its
// diagonals, each half shaded its own way), and the hatch is then inside the call, where no depth for the whole call
// mends it. A triangle that shares a corner with an earlier triangle of its own call, lies over it the same way and is
// on its plane (their depths at the point inside it differ by less than two render pixels of its slope) is a layer over
// it, and the call is drawn in runs of the triangles of one layer, each layer the call's slope nearer than the one under
// it, so that the later triangle covers the earlier one as a later call does. One folded over another (a box's far face
// seen through its near one's corner) isn't on its plane, and leaves the call drawn whole.
//
// The framebuffer renderer keeps one of these for each framebuffer pair it draws, asks it for each triangle call's
// overlay depth (InstanceDrawCall's overlayDepth) and, for a call with layers of its own, its runs (overlayRunStart and
// overlayRunCount, in the renderer's coplanarRunVector), and pulls each one's viewport's far end in by it. It keeps what
// each call got for the presents after the first that draw the same workload (CoplanarOverlayPair, below): a game frame
// is presented several times at a display's rate, and working it out again at each cost a page most of its presents.
// The triangles and corners a call is worked out against are not kept with the pair: one set of them serves every
// pair, since a pair needs them again only where a call differs from the one kept, and then rebuilds them from its
// kept calls. Kept with each pair, they held up to 32 copies of a large scene's (about 4 MB each where a racing game
// draws a whole track), enough to run a page's heap out. The corners are in flat maps (CoplanarCornerMap), which
// allocate nothing once grown. The code is here, not in rt64_framebuffer_renderer.cpp, so that the lines it adds there
// are few, and stay off the ones a game's own change to that file is likely to touch.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "hle/rt64_game_call.h"
#include "hle/rt64_workload.h"
#include "shared/rt64_f3d_defines.h"

namespace RT64 {
    // A multimap of 64-bit keys, already hashes, to triangle indices, in two flat arrays that keep their memory when
    // cleared, so a frame's corners cost no allocations once the first frames have grown them. A key's values come in
    // no particular order.
    struct CoplanarCornerMap {
        struct Entry {
            uint64_t key;
            uint32_t value;
            uint32_t next; // The bucket's next entry, plus one, or 0.
        };

        std::vector<uint32_t> heads; // Each bucket's first entry, plus one, or 0: a power of two of them.
        std::vector<Entry> entries;

        static size_t bucket(uint64_t key, size_t mask) {
            return size_t((key ^ (key >> 32)) & mask);
        }

        // Empties it, with buckets for at least expected entries.
        void clear(size_t expected = 0) {
            size_t count = 64;
            while (count < expected * 2) {
                count *= 2;
            }

            heads.assign(count, 0);
            entries.clear();
        }

        void insert(uint64_t key, uint32_t value) {
            if ((entries.size() + 1) * 2 > heads.size()) {
                heads.assign(std::max(heads.size() * 2, size_t(64)), 0);
                const size_t mask = heads.size() - 1;
                for (uint32_t e = 0; e < uint32_t(entries.size()); e++) {
                    uint32_t &head = heads[bucket(entries[e].key, mask)];
                    entries[e].next = head;
                    head = e + 1;
                }
            }

            uint32_t &head = heads[bucket(key, heads.size() - 1)];
            entries.push_back({ key, value, head });
            head = uint32_t(entries.size());
        }

        // Calls visit(value) for each value of the key.
        template<typename Visit>
        void forEach(uint64_t key, Visit &&visit) const {
            if (heads.empty()) {
                return;
            }

            for (uint32_t e = heads[bucket(key, heads.size() - 1)]; e != 0; e = entries[e - 1].next) {
                if (entries[e - 1].key == key) {
                    visit(entries[e - 1].value);
                }
            }
        }

        bool contains(uint64_t key) const {
            if (heads.empty()) {
                return false;
            }

            for (uint32_t e = heads[bucket(key, heads.size() - 1)]; e != 0; e = entries[e - 1].next) {
                if (entries[e - 1].key == key) {
                    return true;
                }
            }

            return false;
        }
    };

    struct CoplanarOverlays {
        // An opaque triangle that wrote depth: its corners' screen positions, and the overlay depth it was drawn with.
        struct Triangle {
            float x[3];
            float y[3];
            float overlayDepth;
        };

        // A run of a call's triangles of one layer: its first index from the call's first, its triangles, and its depth.
        struct Run {
            uint32_t indexOffset;
            uint32_t faceCount;
            float overlayDepth;
        };

        // A triangle of the call being drawn: its corners' screen positions, depths and keys, its depth slope a render
        // pixel across and down (0 for one that covers less than a render pixel), and its layer.
        struct CallTriangle {
            Triangle triangle;
            float z[3];
            uint64_t k[3];
            float slope;
            uint32_t layer;
        };

        // The call's triangles so far, and their corners' keys, each with the triangles it is a corner of.
        std::vector<CallTriangle> callTriangles;
        CoplanarCornerMap callCorners;

        // The screen positions (x, y and depth, bit for bit) of the corners of the triangles the pair's opaque draws that
        // write depth have drawn so far, each with the triangles it is a corner of.
        CoplanarCornerMap corners;
        std::vector<Triangle> triangles;

        // And of those triangles themselves, whatever order their corners come in (each with a value of 0).
        CoplanarCornerMap triangleKeys;

        static uint64_t cornerKey(const hlslpp::float3 &s) {
            const float c[3] = { float(s[0]), float(s[1]), float(s[2]) };
            uint32_t bits[3];
            memcpy(bits, c, sizeof(bits));
            uint64_t h = 0x9E3779B97F4A7C15ULL;
            for (uint32_t b : bits) {
                h ^= b;
                h *= 0x100000001B3ULL;
                h ^= h >> 29;
            }

            return h;
        }

        static uint64_t triangleKey(uint64_t a, uint64_t b, uint64_t c) {
            if (a > b) std::swap(a, b);
            if (b > c) std::swap(b, c);
            if (a > b) std::swap(a, b);
            uint64_t h = a;
            h = (h ^ (b + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2))) * 0x100000001B3ULL;
            h = (h ^ (c + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2))) * 0x100000001B3ULL;
            return h;
        }

        static bool inside(const Triangle &t, float px, float py) {
            const float d0 = (t.x[1] - t.x[0]) * (py - t.y[0]) - (t.y[1] - t.y[0]) * (px - t.x[0]);
            const float d1 = (t.x[2] - t.x[1]) * (py - t.y[1]) - (t.y[2] - t.y[1]) * (px - t.x[1]);
            const float d2 = (t.x[0] - t.x[2]) * (py - t.y[2]) - (t.y[0] - t.y[2]) * (px - t.x[2]);
            return ((d0 > 0.0f) && (d1 > 0.0f) && (d2 > 0.0f)) || ((d0 < 0.0f) && (d1 < 0.0f) && (d2 < 0.0f));
        }

        // The depth of the plane through a call's triangle's corners at a screen position.
        static float planeDepth(const CallTriangle &t, float px, float py) {
            const float ax = t.triangle.x[1] - t.triangle.x[0], ay = t.triangle.y[1] - t.triangle.y[0], az = t.z[1] - t.z[0];
            const float bx = t.triangle.x[2] - t.triangle.x[0], by = t.triangle.y[2] - t.triangle.y[0], bz = t.z[2] - t.z[0];
            const float area = ax * by - ay * bx;
            const float dx = px - t.triangle.x[0], dy = py - t.triangle.y[0];
            return t.z[0] + (((dx * by) - (dy * bx)) * az + ((ax * dy) - (ay * dx)) * bz) / area;
        }

        // The overlay depth of a layer of a call drawn overlayDepth nearer, its layers layerDepth apart: a 1024th at most.
        static float layerOverlayDepth(float overlayDepth, uint32_t layer, float layerDepth) {
            return std::min(overlayDepth + float(layer) * layerDepth, 1.0f / 1024.0f);
        }

        // How much nearer than its own depths a triangle call draws, in the depth range's units, or 0, and its triangles
        // remembered if it writes depth. drawsNothing for a call drawn with no triangles or tested against vertex depths
        // (vertexTestZ), scaleX and scaleY from the call's native screen positions to render pixels. A call with layers of
        // its own adds its runs to runs and sets runCount to how many, from runStart; it is 0 for a call drawn whole.
        float draw(const DrawData &drawData, const GameCall &call, bool drawsNothing, float scaleX, float scaleY,
            std::vector<Run> &runs, uint32_t &runStart, uint32_t &runCount)
        {
            runStart = uint32_t(runs.size());
            runCount = 0;

            const interop::OtherMode otherMode = call.shaderDesc.otherMode;
            const bool opaqueDepth = otherMode.zCmp() && (otherMode.cycleType() != G_CYC_COPY) &&
                (otherMode.zSource() != G_ZS_PRIM) && ((otherMode.zMode() == ZMODE_OPA) || (otherMode.zMode() == ZMODE_INTER));
            if (!opaqueDepth || drawsNothing) {
                return 0.0f;
            }

            const uint32_t indexEnd = call.meshDesc.faceIndicesStart + call.callDesc.triangleCount * 3;
            if (indexEnd > drawData.faceIndices.size()) {
                return 0.0f;
            }

            const size_t positions = drawData.posScreen.size();
            bool overlays = false;
            float slope = 0.0f;
            float underDepth = 0.0f;
            uint32_t maxLayer = 0;
            callTriangles.clear();
            callCorners.clear(call.callDesc.triangleCount * 3);
            for (uint32_t i = call.meshDesc.faceIndicesStart; i < indexEnd; i += 3) {
                const uint32_t v[3] = { drawData.faceIndices[i], drawData.faceIndices[i + 1], drawData.faceIndices[i + 2] };
                CallTriangle self = {};
                if ((v[0] >= positions) || (v[1] >= positions) || (v[2] >= positions)) {
                    callTriangles.push_back(self);
                    continue;
                }

                for (uint32_t j = 0; j < 3; j++) {
                    self.triangle.x[j] = float(drawData.posScreen[v[j]][0]);
                    self.triangle.y[j] = float(drawData.posScreen[v[j]][1]);
                    self.z[j] = float(drawData.posScreen[v[j]][2]);
                    self.k[j] = cornerKey(drawData.posScreen[v[j]]);
                }

                // The triangle's depth slope a render pixel across and down, from its corners' native screen positions.
                // One that covers less than a render pixel is left out: seen edge on, its slope is no measure of the
                // surface's.
                const float abx = (self.triangle.x[1] - self.triangle.x[0]) * scaleX, aby = (self.triangle.y[1] - self.triangle.y[0]) * scaleY, abz = self.z[1] - self.z[0];
                const float acx = (self.triangle.x[2] - self.triangle.x[0]) * scaleX, acy = (self.triangle.y[2] - self.triangle.y[0]) * scaleY, acz = self.z[2] - self.z[0];
                const float area = abx * acy - aby * acx;
                if (std::abs(area) >= 2.0f) {
                    const float dzdx = (abz * acy - aby * acz) / area;
                    const float dzdy = (abx * acz - abz * acx) / area;
                    self.slope = std::max(std::abs(dzdx), std::abs(dzdy));
                }

                // The points it lies over another by: its middle, and one nearer each corner.
                float px[4], py[4], pz[4];
                const float *coords[3] = { self.triangle.x, self.triangle.y, self.z };
                float *out[3] = { px, py, pz };
                for (uint32_t j = 0; j < 3; j++) {
                    const float c0 = coords[j][0], c1 = coords[j][1], c2 = coords[j][2];
                    out[j][0] = (c0 + c1 + c2) / 3.0f;
                    out[j][1] = (4.0f * c0 + c1 + c2) / 6.0f;
                    out[j][2] = (c0 + 4.0f * c1 + c2) / 6.0f;
                    out[j][3] = (c0 + c1 + 4.0f * c2) / 6.0f;
                }

                // A layer over an earlier triangle of its own call that it shares a corner with, lies over and is on the
                // plane of, the layer above the highest such.
                const uint64_t (&k)[3] = self.k;
                const uint64_t selfKey = triangleKey(k[0], k[1], k[2]);
                if (self.slope > 0.0f) {
                    for (uint64_t key : k) {
                        callCorners.forEach(key, [&](uint32_t underIndex) {
                            const CallTriangle &under = callTriangles[underIndex];
                            if ((under.slope <= 0.0f) || (under.layer + 1 <= self.layer) || (triangleKey(under.k[0], under.k[1], under.k[2]) == selfKey)) {
                                return;
                            }

                            for (uint32_t j = 0; j < 4; j++) {
                                if (inside(under.triangle, px[j], py[j]) && (std::abs(planeDepth(under, px[j], py[j]) - pz[j]) <= 2.0f * self.slope)) {
                                    self.layer = under.layer + 1;
                                    break;
                                }
                            }
                        });
                    }
                }

                maxLayer = std::max(maxLayer, self.layer);
                for (uint64_t key : k) {
                    callCorners.insert(key, uint32_t(callTriangles.size()));
                }

                callTriangles.push_back(self);

                // A triangle that meets the earlier layer at a corner may lie over it, and its depth slope counts toward
                // how much nearer: the triangles of a layer with more corners than the other lie over it with one or two
                // corners of their own.
                const uint32_t shared = uint32_t(corners.contains(k[0])) + uint32_t(corners.contains(k[1])) + uint32_t(corners.contains(k[2]));
                if (shared == 0) {
                    continue;
                }

                if (!triangleKeys.contains(selfKey)) {
                    // It lies over an earlier triangle it shares a corner with where a point inside it, its middle or one
                    // nearer a corner, is inside that triangle: one laid beside earlier triangles only meets them.
                    for (uint64_t key : k) {
                        corners.forEach(key, [&](uint32_t underIndex) {
                            const Triangle &under = triangles[underIndex];
                            for (uint32_t j = 0; j < 4; j++) {
                                if (inside(under, px[j], py[j])) {
                                    overlays = true;
                                    underDepth = std::max(underDepth, under.overlayDepth);
                                    break;
                                }
                            }
                        });
                    }
                }

                slope = std::max(slope, self.slope);
            }

            // At least a few steps of 32-bit depth near its far end, and never more than a 16384th of the range over the
            // layer under it, whatever a triangle's slope says, nor more than a 1024th in all, however many layers are
            // stacked. A call's own layers are as far apart.
            const float layerDepth = std::clamp(slope, 1.0f / 1048576.0f, 1.0f / 16384.0f);
            float overlayDepth = 0.0f;
            if (overlays && (slope > 0.0f)) {
                overlayDepth = layerOverlayDepth(underDepth, 1, layerDepth);
            }

            // A call with layers of its own is drawn in runs of the triangles of one layer, in its order.
            if (maxLayer > 0) {
                for (uint32_t t = 0; t < uint32_t(callTriangles.size()); t++) {
                    const float depth = layerOverlayDepth(overlayDepth, callTriangles[t].layer, layerDepth);
                    if ((runCount > 0) && (runs.back().overlayDepth == depth)) {
                        runs.back().faceCount++;
                    }
                    else {
                        runs.push_back({ t * 3, 1, depth });
                        runCount++;
                    }
                }
            }

            if (otherMode.zUpd()) {
                for (uint32_t t = 0; t < uint32_t(callTriangles.size()); t++) {
                    const CallTriangle &self = callTriangles[t];
                    const uint32_t i = call.meshDesc.faceIndicesStart + t * 3;
                    const uint32_t v[3] = { drawData.faceIndices[i], drawData.faceIndices[i + 1], drawData.faceIndices[i + 2] };
                    if ((v[0] >= positions) || (v[1] >= positions) || (v[2] >= positions)) {
                        continue;
                    }

                    for (uint32_t j = 0; j < 3; j++) {
                        corners.insert(self.k[j], uint32_t(triangles.size()));
                    }

                    Triangle triangle = self.triangle;
                    triangle.overlayDepth = layerOverlayDepth(overlayDepth, self.layer, layerDepth);
                    triangles.push_back(triangle);
                    triangleKeys.insert(triangleKey(self.k[0], self.k[1], self.k[2]), 0);
                }
            }

            return overlayDepth;
        }

        // Forgets every triangle, for a pair drawn again from its first call. The containers keep their memory.
        void reset() {
            callTriangles.clear();
            callCorners.clear();
            corners.clear();
            triangles.clear();
            triangleKeys.clear();
        }
    };

    // The overlay depths and runs of one framebuffer pair of one workload, worked out at the first present that draws it
    // and given again at the presents after it, which draw the same game frame interpolated (RT64 presents a workload at
    // the display's rate, several times a game frame): what a call gets depends only on the workload's screen positions,
    // indices and calls, fixed once its RSP work is done, and on the scales and drawsNothing given with it, which are
    // kept and compared. A call that differs from the one kept at its place in the pair (another scale after a resize, a
    // workload drawn only up to a call in the debugger) has its own worked out again, after the overlays are brought up
    // to it by drawing the kept calls before it again, in the pairs' shared overlays (CoplanarOverlayPairs), emptied as
    // each pair begins.
    struct CoplanarOverlayPair {
        struct Call {
            const GameCall *call;
            bool drawsNothing;
            float scaleX;
            float scaleY;
            float overlayDepth;
            uint32_t runStart;
            uint32_t runCount;
        };

        uint64_t workloadId = 0;
        uint32_t fbPairIndex = 0;
        uint64_t lastUse = 0;
        std::vector<Call> calls;
        std::vector<CoplanarOverlays::Run> runs;

        // How many of the kept calls the shared overlays have drawn since this pair began, and the place of this present's
        // next call.
        uint32_t drawn = 0;
        uint32_t cursor = 0;

        // The shared overlays and their scratch runs, set by CoplanarOverlayPairs::begin().
        CoplanarOverlays *overlaysPtr = nullptr;
        std::vector<CoplanarOverlays::Run> *replayRunsPtr = nullptr;

        // Forgets every call, for another workload's pair.
        void reset(uint64_t newWorkloadId, uint32_t newFbPairIndex) {
            workloadId = newWorkloadId;
            fbPairIndex = newFbPairIndex;
            calls.clear();
            runs.clear();
            drawn = 0;
            cursor = 0;
        }

        // CoplanarOverlays::draw(), from what was kept where it can be. The call's runs are added to frameRuns.
        float draw(const DrawData &drawData, const GameCall &call, bool drawsNothing, float scaleX, float scaleY,
            std::vector<CoplanarOverlays::Run> &frameRuns, uint32_t &runStart, uint32_t &runCount)
        {
            CoplanarOverlays &overlays = *overlaysPtr;
            std::vector<CoplanarOverlays::Run> &replayRuns = *replayRunsPtr;
            const bool same = (cursor < calls.size()) && (calls[cursor].call == &call) && (calls[cursor].drawsNothing == drawsNothing) &&
                (calls[cursor].scaleX == scaleX) && (calls[cursor].scaleY == scaleY);
            if (!same) {
                // The overlays as the kept calls before this one leave them.
                if (drawn > cursor) {
                    overlays.reset();
                    drawn = 0;
                }

                for (; drawn < cursor; drawn++) {
                    const Call &kept = calls[drawn];
                    uint32_t replayStart, replayCount;
                    replayRuns.clear();
                    overlays.draw(drawData, *kept.call, kept.drawsNothing, kept.scaleX, kept.scaleY, replayRuns, replayStart, replayCount);
                }

                calls.resize(cursor);
                runs.resize(calls.empty() ? 0 : (calls.back().runStart + calls.back().runCount));

                Call kept = { &call, drawsNothing, scaleX, scaleY, 0.0f, 0, 0 };
                kept.overlayDepth = overlays.draw(drawData, call, drawsNothing, scaleX, scaleY, runs, kept.runStart, kept.runCount);
                calls.push_back(kept);
                drawn++;
            }

            const Call &kept = calls[cursor];
            cursor++;
            runStart = uint32_t(frameRuns.size());
            runCount = kept.runCount;
            frameRuns.insert(frameRuns.end(), runs.begin() + kept.runStart, runs.begin() + kept.runStart + kept.runCount);
            return kept.overlayDepth;
        }
    };

    // The pairs of the workloads presented lately, more than a present draws, and the overlays they share.
    struct CoplanarOverlayPairs {
        static constexpr size_t MaxPairs = 32;
        std::vector<CoplanarOverlayPair> pairs;
        uint64_t uses = 0;

        // The triangles and corners of the pair begun last, as far as it has drawn (its drawn): emptied as each pair
        // begins, which is cheap, as they keep their memory. A pair whose calls all match its kept ones never reads them.
        CoplanarOverlays overlays;
        std::vector<CoplanarOverlays::Run> replayRuns;

        // A workload still being recorded has no id yet (0) and grows between draws (the framebuffers State draws to
        // RDRAM): its pairs are worked out each time, in this one, never kept.
        CoplanarOverlayPair unrecorded;

        // The pair a workload's framebuffer pair is drawn with, from its first call: the one kept for it, or else the
        // least lately used one, forgotten.
        CoplanarOverlayPair &begin(uint64_t workloadId, uint32_t fbPairIndex) {
            CoplanarOverlayPair &pair = beginPair(workloadId, fbPairIndex);
            overlays.reset();
            pair.drawn = 0;
            pair.overlaysPtr = &overlays;
            pair.replayRunsPtr = &replayRuns;
            return pair;
        }

    private:
        CoplanarOverlayPair &beginPair(uint64_t workloadId, uint32_t fbPairIndex) {
            if (workloadId == 0) {
                unrecorded.reset(0, fbPairIndex);
                return unrecorded;
            }

            uses++;
            CoplanarOverlayPair *pair = nullptr;
            for (CoplanarOverlayPair &kept : pairs) {
                if ((kept.workloadId == workloadId) && (kept.fbPairIndex == fbPairIndex)) {
                    pair = &kept;
                    break;
                }
            }

            if (pair == nullptr) {
                if (pairs.size() < MaxPairs) {
                    pairs.emplace_back();
                    pair = &pairs.back();
                }
                else {
                    pair = &(*std::min_element(pairs.begin(), pairs.end(), [](const CoplanarOverlayPair &a, const CoplanarOverlayPair &b) {
                        return a.lastUse < b.lastUse;
                    }));
                }

                pair->reset(workloadId, fbPairIndex);
            }

            pair->lastUse = uses;
            pair->cursor = 0;
            return *pair;
        }
    };
}
