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
// The framebuffer renderer keeps one of these for each framebuffer pair it draws, asks it for each triangle call's
// overlay depth (InstanceDrawCall's overlayDepth) and pulls that call's viewport's far end in by it. The code is here,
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
        // An opaque triangle that wrote depth: its corners' screen positions, and the overlay depth its call was drawn with.
        struct Triangle {
            float x[3];
            float y[3];
            float overlayDepth;
        };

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

        // How much nearer than its own depths a triangle call draws, in the depth range's units, or 0, and its triangles
        // remembered if it writes depth. drawsNothing for a call drawn with no triangles or tested against vertex depths
        // (vertexTestZ), scaleX and scaleY from the call's native screen positions to render pixels.
        float draw(const DrawData &drawData, const GameCall &call, bool drawsNothing, float scaleX, float scaleY) {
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
            for (uint32_t i = call.meshDesc.faceIndicesStart; i < indexEnd; i += 3) {
                const uint32_t v[3] = { drawData.faceIndices[i], drawData.faceIndices[i + 1], drawData.faceIndices[i + 2] };
                if ((v[0] >= positions) || (v[1] >= positions) || (v[2] >= positions)) {
                    continue;
                }

                // A triangle that meets the earlier layer at a corner may lie over it, and its depth slope counts toward
                // how much nearer: the triangles of a layer with more corners than the other lie over it with one or two
                // corners of their own.
                const uint64_t k[3] = { cornerKey(drawData.posScreen[v[0]]), cornerKey(drawData.posScreen[v[1]]), cornerKey(drawData.posScreen[v[2]]) };
                const uint32_t shared = uint32_t((corners.find(k[0]) != corners.end()) + (corners.find(k[1]) != corners.end()) +
                    (corners.find(k[2]) != corners.end()));
                if (shared == 0) {
                    continue;
                }

                if (triangleKeys.count(triangleKey(k[0], k[1], k[2])) == 0) {
                    // It lies over an earlier triangle it shares a corner with where a point inside it, its middle or one
                    // nearer a corner, is inside that triangle: one laid beside earlier triangles only meets them.
                    float px[4], py[4];
                    for (uint32_t j = 0; j < 2; j++) {
                        const float c0 = float(drawData.posScreen[v[0]][j]), c1 = float(drawData.posScreen[v[1]][j]), c2 = float(drawData.posScreen[v[2]][j]);
                        float *out = (j == 0) ? px : py;
                        out[0] = (c0 + c1 + c2) / 3.0f;
                        out[1] = (4.0f * c0 + c1 + c2) / 6.0f;
                        out[2] = (c0 + 4.0f * c1 + c2) / 6.0f;
                        out[3] = (c0 + c1 + 4.0f * c2) / 6.0f;
                    }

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

                // The triangle's depth slope a render pixel across and down, from its corners' native screen positions.
                // One that covers less than a render pixel is left out: seen edge on, its slope is no measure of the
                // surface's.
                const hlslpp::float3 &a = drawData.posScreen[v[0]];
                const hlslpp::float3 &b = drawData.posScreen[v[1]];
                const hlslpp::float3 &c = drawData.posScreen[v[2]];
                const float abx = (float(b[0]) - float(a[0])) * scaleX, aby = (float(b[1]) - float(a[1])) * scaleY, abz = float(b[2]) - float(a[2]);
                const float acx = (float(c[0]) - float(a[0])) * scaleX, acy = (float(c[1]) - float(a[1])) * scaleY, acz = float(c[2]) - float(a[2]);
                const float area = abx * acy - aby * acx;
                if (std::abs(area) < 2.0f) {
                    continue;
                }

                const float dzdx = (abz * acy - aby * acz) / area;
                const float dzdy = (abx * acz - abz * acx) / area;
                slope = std::max(slope, std::max(std::abs(dzdx), std::abs(dzdy)));
            }

            // At least a few steps of 32-bit depth near its far end, and never more than a 16384th of the range over the
            // layer under it, whatever a triangle's slope says, nor more than a 1024th in all, however many layers are
            // stacked.
            float overlayDepth = 0.0f;
            if (overlays && (slope > 0.0f)) {
                overlayDepth = std::min(underDepth + std::clamp(slope, 1.0f / 1048576.0f, 1.0f / 16384.0f), 1.0f / 1024.0f);
            }

            if (otherMode.zUpd()) {
                for (uint32_t i = call.meshDesc.faceIndicesStart; i < indexEnd; i += 3) {
                    const uint32_t v[3] = { drawData.faceIndices[i], drawData.faceIndices[i + 1], drawData.faceIndices[i + 2] };
                    if ((v[0] >= positions) || (v[1] >= positions) || (v[2] >= positions)) {
                        continue;
                    }

                    const uint64_t k[3] = { cornerKey(drawData.posScreen[v[0]]), cornerKey(drawData.posScreen[v[1]]), cornerKey(drawData.posScreen[v[2]]) };
                    Triangle triangle;
                    for (uint32_t j = 0; j < 3; j++) {
                        triangle.x[j] = float(drawData.posScreen[v[j]][0]);
                        triangle.y[j] = float(drawData.posScreen[v[j]][1]);
                        corners.emplace(k[j], uint32_t(triangles.size()));
                    }

                    triangle.overlayDepth = overlayDepth;
                    triangles.push_back(triangle);
                    triangleKeys.insert(triangleKey(k[0], k[1], k[2]));
                }
            }

            return overlayDepth;
        }
    };
}
