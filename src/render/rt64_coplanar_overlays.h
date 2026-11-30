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
// overlayRunCount, in the renderer's coplanarRunVector), and pulls each one's viewport's far end in by it. The code is here,
// not in rt64_framebuffer_renderer.cpp, so that the lines it adds there are few, and stay off the ones a game's own
// change to that file is likely to touch.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "hle/rt64_game_call.h"
#include "hle/rt64_workload.h"
#include "shared/rt64_f3d_defines.h"

namespace RT64 {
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
        std::unordered_multimap<uint64_t, uint32_t> callCorners;

        // The screen positions (x, y and depth, bit for bit) of the corners of the triangles the pair's opaque draws that
        // write depth have drawn so far, each with the triangles it is a corner of.
        std::unordered_multimap<uint64_t, uint32_t> corners;
        std::vector<Triangle> triangles;

        // And of those triangles themselves, whatever order their corners come in.
        std::unordered_set<uint64_t> triangleKeys;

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
            callCorners.clear();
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
                        const auto range = callCorners.equal_range(key);
                        for (auto it = range.first; it != range.second; it++) {
                            const CallTriangle &under = callTriangles[it->second];
                            if ((under.slope <= 0.0f) || (under.layer + 1 <= self.layer) || (triangleKey(under.k[0], under.k[1], under.k[2]) == selfKey)) {
                                continue;
                            }

                            for (uint32_t j = 0; j < 4; j++) {
                                if (inside(under.triangle, px[j], py[j]) && (std::abs(planeDepth(under, px[j], py[j]) - pz[j]) <= 2.0f * self.slope)) {
                                    self.layer = under.layer + 1;
                                    break;
                                }
                            }
                        }
                    }
                }

                maxLayer = std::max(maxLayer, self.layer);
                for (uint64_t key : k) {
                    callCorners.emplace(key, uint32_t(callTriangles.size()));
                }

                callTriangles.push_back(self);

                // A triangle that meets the earlier layer at a corner may lie over it, and its depth slope counts toward
                // how much nearer: the triangles of a layer with more corners than the other lie over it with one or two
                // corners of their own.
                const uint32_t shared = uint32_t((corners.find(k[0]) != corners.end()) + (corners.find(k[1]) != corners.end()) +
                    (corners.find(k[2]) != corners.end()));
                if (shared == 0) {
                    continue;
                }

                if (triangleKeys.count(selfKey) == 0) {
                    // It lies over an earlier triangle it shares a corner with where a point inside it, its middle or one
                    // nearer a corner, is inside that triangle: one laid beside earlier triangles only meets them.
                    for (uint64_t key : k) {
                        const auto range = corners.equal_range(key);
                        for (auto it = range.first; it != range.second; it++) {
                            const Triangle &under = triangles[it->second];
                            for (uint32_t j = 0; j < 4; j++) {
                                if (inside(under, px[j], py[j])) {
                                    overlays = true;
                                    underDepth = std::max(underDepth, under.overlayDepth);
                                    break;
                                }
                            }
                        }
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
                        corners.emplace(self.k[j], uint32_t(triangles.size()));
                    }

                    Triangle triangle = self.triangle;
                    triangle.overlayDepth = layerOverlayDepth(overlayDepth, self.layer, layerDepth);
                    triangles.push_back(triangle);
                    triangleKeys.insert(triangleKey(self.k[0], self.k[1], self.k[2]));
                }
            }

            return overlayDepth;
        }
    };
}
