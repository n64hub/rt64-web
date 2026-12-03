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
// draws a whole track), enough to run a page's heap out. The corners are in one flat table (CoplanarCorners), which
// allocates nothing once grown and is read once for each corner of a call, however many of its triangles share it.
// What a vertex's tests find (behind the camera, past a side of the scissor) is worked out once in a call too, and a
// triangle's box once, not at each triangle tested against it; none of it changes what a call gets.
//
// A triangle wholly off the screen (every corner behind the camera, or past one side of its call's scissor by more than
// a quarter of it) is left out of all of it: nothing it lies over or under shows, so every layer on the screen is still
// found, and in the same order. What changes is how far: a call is no longer drawn nearer for an off-screen triangle of
// its own lying over an earlier one, nor for one under it, and its layers are as far apart as its triangles on the
// screen are steep. A racing game draws a whole track each frame, most of it off the screen, and working all of it out
// cost Rush 2's page two fifths of its presents in a race.
//
// The code is here, not in rt64_framebuffer_renderer.cpp, so that the lines it adds there are few, and stay off the
// ones a game's own change to that file is likely to touch.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "../include/rt64_extended_gbi.h"
#include "hle/rt64_game_call.h"
#include "hle/rt64_workload.h"
#include "shared/rt64_f3d_defines.h"

namespace RT64 {
    // The corners of a framebuffer pair's triangles, each screen position (x, y and depth, bit for bit, as a 64-bit hash
    // of them) once, with the triangles of the pair's opaque calls that wrote depth before the call being drawn that it
    // is a corner of (its pair list), in one flat table, open addressed, that keeps its memory and is emptied at once (a
    // new generation): a frame's corners cost no allocations once the first frames have grown it. The call being drawn
    // has its corners again in a small array of its own (callCorners), each with the call's triangles so far that it is
    // a corner of (its call list), and the call's vertices theirs: the table is read once for each corner of a call
    // and written once more at its end, however many of its triangles share the corner. A list's values come in no
    // particular order.
    struct CoplanarCorners {
        struct Corner {
            uint64_t key;
            uint32_t generation; // The table's while the corner is in it.
            uint32_t pairHead; // Its pair list's first node in pairNodes, plus one, or 0.
            uint32_t callStamp; // The call's while it is in callCorners, at callIndex.
            uint32_t callIndex;
        };

        struct CallCorner {
            uint64_t key;
            uint32_t corner; // Its slot in the table.
            uint32_t pairHead; // Its pair list's, which doesn't change in the call.
            uint32_t callHead; // Its call list's first node in callNodes, plus one, or 0.
            uint32_t newHead; // And of the nodes the call adds to its pair list at its end, the last one's too.
            uint32_t newTail;
        };

        struct Node {
            uint32_t value;
            uint32_t next; // The list's next node, plus one, or 0.
        };

        // Each vertex's corner in callCorners, while its stamp is the call's.
        struct VertexCorner {
            uint32_t stamp;
            uint32_t callIndex;
        };

        std::vector<Corner> table; // A power of two of slots, at most half of them in use.
        size_t used = 0;
        uint32_t generation = 1;
        uint32_t callStamp = 0;
        std::vector<Node> pairNodes;
        std::vector<Node> callNodes;
        std::vector<CallCorner> callCorners;
        std::vector<VertexCorner> vertexCorners;

        void clear() {
            used = 0;
            pairNodes.clear();
            if (++generation == 0) {
                for (Corner &c : table) {
                    c.generation = 0;
                }

                generation = 1;
            }
        }

        static size_t slot(uint64_t key, size_t mask) {
            return size_t((key ^ (key >> 32)) & mask);
        }

        // Begins a call that adds at most count corners, of vertices below vertexCount. No corner moves in the table
        // until the next call begins.
        void beginCall(size_t count, size_t vertexCount) {
            callNodes.clear();
            callCorners.clear();
            if (++callStamp == 0) {
                for (Corner &c : table) {
                    c.callStamp = 0;
                }

                for (VertexCorner &v : vertexCorners) {
                    v.stamp = 0;
                }

                callStamp = 1;
            }

            if (vertexCorners.size() < vertexCount) {
                vertexCorners.resize(vertexCount, VertexCorner{ 0, 0 });
            }

            size_t size = std::max(table.size(), size_t(64));
            while ((used + count) * 2 > size) {
                size *= 2;
            }

            if (size != table.size()) {
                std::vector<Corner> old(size, Corner{ 0, 0, 0, 0, 0 });
                old.swap(table);
                const size_t mask = size - 1;
                for (const Corner &c : old) {
                    if (c.generation == generation) {
                        size_t i = slot(c.key, mask);
                        while (table[i].generation == generation) {
                            i = (i + 1) & mask;
                        }

                        table[i] = c;
                    }
                }
            }
        }

        // The corner in callCorners of a vertex of the call, below vertexCount: key() is its key, asked once in the call.
        template<typename Key>
        uint32_t vertexCorner(uint32_t vertex, Key &&key) {
            VertexCorner &v = vertexCorners[vertex];
            if (v.stamp != callStamp) {
                v.stamp = callStamp;
                v.callIndex = callCorner(key());
            }

            return v.callIndex;
        }

        // The corner in callCorners of a key, added to the table if it isn't in it.
        uint32_t callCorner(uint64_t key) {
            const size_t mask = table.size() - 1;
            size_t i = slot(key, mask);
            while (table[i].generation == generation) {
                if (table[i].key == key) {
                    break;
                }

                i = (i + 1) & mask;
            }

            Corner &c = table[i];
            if (c.generation != generation) {
                c = { key, generation, 0, 0, 0 };
                used++;
            }

            if (c.callStamp != callStamp) {
                c.callStamp = callStamp;
                c.callIndex = uint32_t(callCorners.size());
                callCorners.push_back({ key, uint32_t(i), c.pairHead, 0, 0, 0 });
            }

            return c.callIndex;
        }

        uint64_t key(uint32_t callIndex) const {
            return callCorners[callIndex].key;
        }

        bool inPair(uint32_t callIndex) const {
            return callCorners[callIndex].pairHead != 0;
        }

        void addToCall(uint32_t callIndex, uint32_t value) {
            CallCorner &c = callCorners[callIndex];
            callNodes.push_back({ value, c.callHead });
            c.callHead = uint32_t(callNodes.size());
        }

        // Adds a value to the corner's pair list at the call's end (endCall()), so that the call doesn't see it.
        void addToPair(uint32_t callIndex, uint32_t value) {
            CallCorner &c = callCorners[callIndex];
            pairNodes.push_back({ value, c.newHead });
            c.newTail = (c.newHead == 0) ? uint32_t(pairNodes.size()) : c.newTail;
            c.newHead = uint32_t(pairNodes.size());
        }

        void endCall() {
            for (CallCorner &c : callCorners) {
                if (c.newHead != 0) {
                    pairNodes[c.newTail - 1].next = c.pairHead;
                    table[c.corner].pairHead = c.newHead;
                }
            }
        }

        // Calls visit(value) for each value of the corner's pair list, or of its call list.
        template<typename Visit>
        void forEachInPair(uint32_t callIndex, Visit &&visit) const {
            for (uint32_t n = callCorners[callIndex].pairHead; n != 0; n = pairNodes[n - 1].next) {
                visit(pairNodes[n - 1].value);
            }
        }

        template<typename Visit>
        void forEachInCall(uint32_t callIndex, Visit &&visit) const {
            for (uint32_t n = callCorners[callIndex].callHead; n != 0; n = callNodes[n - 1].next) {
                visit(callNodes[n - 1].value);
            }
        }
    };

    struct CoplanarOverlays {
        // An opaque triangle that wrote depth: its corners' screen positions, their box, and the overlay depth it was
        // drawn with.
        struct Triangle {
            float x[3];
            float y[3];
            float minX, maxX, minY, maxY;
            float overlayDepth;
        };

        // A run of a call's triangles of one layer: its first index from the call's first, its triangles, and its depth.
        struct Run {
            uint32_t indexOffset;
            uint32_t faceCount;
            float overlayDepth;
        };

        // A triangle of the call being drawn: its corners' screen positions, depths and keys, its depth slope a render
        // pixel across and down (0 for one that covers less than a render pixel), its layer, and whether every corner is
        // in front of the camera (one that isn't is drawn clipped, and its screen positions don't bound what it covers).
        struct CallTriangle {
            Triangle triangle;
            float z[3];
            uint32_t c[3];
            uint64_t key;
            float slope;
            uint32_t layer;
            bool inFront;
        };

        // The call's triangles on the screen so far, and the layer of each of its triangles so far, in its order.
        std::vector<CallTriangle> callTriangles;
        std::vector<uint32_t> callLayers;

        // What a vertex's tests found (Code*), while its stamp is the call's.
        enum : uint32_t {
            CodeNotTransformed = 1,
            CodeBehind = 2, // Transformed, and not in front of the camera.
            CodeAbove = 4,
            CodeBelow = 8,
            CodeLeft = 16,
            CodeRight = 32,
            CodeOrigin = 64, // Its viewport has an extended origin, or it has none.
        };

        struct VertexCode {
            uint32_t stamp;
            uint32_t code;
        };

        std::vector<VertexCode> vertexCodes;
        uint32_t codeStamp = 0;

        uint32_t nextCodeStamp() {
            if (++codeStamp == 0) {
                for (VertexCode &vc : vertexCodes) {
                    vc.stamp = 0;
                }

                codeStamp = 1;
            }

            return codeStamp;
        }

        // The triangles the pair's opaque draws that write depth have drawn so far, and each one's key (triangleKey()),
        // whatever order its corners come in.
        std::vector<Triangle> triangles;
        std::vector<uint64_t> triangleKeys;

        // Their corners and the call's.
        CoplanarCorners corners;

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
            if (!(((d0 > 0.0f) && (d1 > 0.0f)) || ((d0 < 0.0f) && (d1 < 0.0f)))) {
                return false;
            }

            const float d2 = (t.x[0] - t.x[2]) * (py - t.y[2]) - (t.y[0] - t.y[2]) * (px - t.x[2]);
            return (d0 > 0.0f) ? (d2 > 0.0f) : (d2 < 0.0f);
        }

        // Whether a triangle's box misses the box of the points it is tested with: then none of them is inside it.
        static bool missesBox(const Triangle &t, float minX, float maxX, float minY, float maxY) {
            return (t.maxX < minX) || (t.minX > maxX) || (t.maxY < minY) || (t.minY > maxY);
        }

        // Which side of the line from a to b a point is on, by the sign.
        static float side(float ax, float ay, float bx, float by, float px, float py) {
            return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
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

            // What a triangle wholly off the screen is under or lies over can't show, so it is left out: one with every
            // corner behind the camera, or past one side of the call's scissor by more than a quarter of its width or
            // height (what lies under an overlay that reaches onto the screen is kept), for a scissor at the screen's own
            // origin. A triangle's native screen positions are placed as its scissor is, whether the picture is widened
            // to the window or kept 4:3 in its middle, unless its viewport has an extended origin: one's are tested
            // only up and down. The file's header says what that changes.
            const size_t positions = drawData.posScreen.size();
            const size_t transformed = drawData.posTransformed.size();
            const FixedRect &scissor = call.callDesc.scissorRect;
            const bool scissorSet = !scissor.isEmpty() && (call.callDesc.scissorLeftOrigin == G_EX_ORIGIN_NONE) &&
                (call.callDesc.scissorRightOrigin == G_EX_ORIGIN_NONE);
            float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;
            if (scissorSet) {
                const float left = float(scissor.ulx) / 4.0f, right = float(scissor.lrx) / 4.0f;
                const float top = float(scissor.uly) / 4.0f, bottom = float(scissor.lry) / 4.0f;
                minX = left - (right - left) / 4.0f;
                maxX = right + (right - left) / 4.0f;
                minY = top - (bottom - top) / 4.0f;
                maxY = bottom + (bottom - top) / 4.0f;
            }

            // Each vertex's tests, worked out once in the call (vertexCode()), and the triangle's from its corners'.
            const uint32_t codeStamp = nextCodeStamp();
            auto vertexCode = [&](uint32_t vertex) {
                VertexCode &vc = vertexCodes[vertex];
                if (vc.stamp == codeStamp) {
                    return vc.code;
                }

                uint32_t code = 0;
                if (vertex >= transformed) {
                    code |= CodeNotTransformed;
                }
                else if (!(drawData.posTransformed[vertex][3] > 0.0f)) {
                    code |= CodeBehind;
                }

                if (scissorSet) {
                    const hlslpp::float3 &p = drawData.posScreen[vertex];
                    const float x = float(p[0]), y = float(p[1]);
                    code |= ((y < minY) ? CodeAbove : 0) | ((y > maxY) ? CodeBelow : 0) | ((x < minX) ? CodeLeft : 0) | ((x > maxX) ? CodeRight : 0);
                    const size_t transformsIndex = (vertex < drawData.viewProjIndices.size()) ? drawData.viewProjIndices[vertex] : SIZE_MAX;
                    if ((transformsIndex >= drawData.viewportOrigins.size()) || (drawData.viewportOrigins[transformsIndex] != G_EX_ORIGIN_NONE)) {
                        code |= CodeOrigin;
                    }
                }

                vc = { codeStamp, code };
                return code;
            };

            auto offScreen = [&](uint32_t all, uint32_t any) {
                if (all & CodeBehind) {
                    return true;
                }

                // Only a triangle wholly in front of the camera is where its screen positions say.
                if (!scissorSet || (any & (CodeNotTransformed | CodeBehind))) {
                    return false;
                }

                if (all & (CodeAbove | CodeBelow)) {
                    return true;
                }

                return !(any & CodeOrigin) && ((all & (CodeLeft | CodeRight)) != 0);
            };

            bool overlays = false;
            float slope = 0.0f;
            float underDepth = 0.0f;
            uint32_t maxLayer = 0;
            callTriangles.clear();
            callLayers.clear();
            if (vertexCodes.size() < positions) {
                vertexCodes.resize(positions, VertexCode{ 0, 0 });
            }

            corners.beginCall(size_t(call.callDesc.triangleCount) * 3, positions);
            for (uint32_t i = call.meshDesc.faceIndicesStart; i < indexEnd; i += 3) {
                const uint32_t v[3] = { drawData.faceIndices[i], drawData.faceIndices[i + 1], drawData.faceIndices[i + 2] };
                if ((v[0] >= positions) || (v[1] >= positions) || (v[2] >= positions)) {
                    // In the layer of the triangle before it, so that it doesn't split a run.
                    callLayers.push_back(callLayers.empty() ? 0 : callLayers.back());
                    continue;
                }

                const uint32_t c0 = vertexCode(v[0]), c1 = vertexCode(v[1]), c2 = vertexCode(v[2]);
                const uint32_t all = c0 & c1 & c2, any = c0 | c1 | c2;
                if (offScreen(all, any)) {
                    callLayers.push_back(callLayers.empty() ? 0 : callLayers.back());
                    continue;
                }

                CallTriangle self = {};

                for (uint32_t j = 0; j < 3; j++) {
                    self.triangle.x[j] = float(drawData.posScreen[v[j]][0]);
                    self.triangle.y[j] = float(drawData.posScreen[v[j]][1]);
                    self.z[j] = float(drawData.posScreen[v[j]][2]);
                    self.c[j] = corners.vertexCorner(v[j], [&]() { return cornerKey(drawData.posScreen[v[j]]); });
                }

                Triangle &box = self.triangle;
                box.minX = std::min({ box.x[0], box.x[1], box.x[2] });
                box.maxX = std::max({ box.x[0], box.x[1], box.x[2] });
                box.minY = std::min({ box.y[0], box.y[1], box.y[2] });
                box.maxY = std::max({ box.y[0], box.y[1], box.y[2] });

                self.inFront = !(any & (CodeNotTransformed | CodeBehind));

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

                const float pMinX = std::min({ px[0], px[1], px[2], px[3] }), pMaxX = std::max({ px[0], px[1], px[2], px[3] });
                const float pMinY = std::min({ py[0], py[1], py[2], py[3] }), pMaxY = std::max({ py[0], py[1], py[2], py[3] });

                // A layer over an earlier triangle of its own call that it shares a corner with, lies over and is on the
                // plane of, the layer above the highest such. Each such triangle is tested once, however many corners it
                // shares, and one that shares an edge with it with its third corner on the edge's other side, beside it as
                // a mesh's triangles are, lies under none of its points when both are wholly in front of the camera: most of
                // a call's are its neighbours in a mesh.
                const uint32_t (&c)[3] = self.c;
                self.key = triangleKey(corners.key(c[0]), corners.key(c[1]), corners.key(c[2]));
                if (self.slope > 0.0f) {
                    auto liesOver = [&](const CallTriangle &under) {
                        if ((under.slope <= 0.0f) || (under.layer + 1 <= self.layer) || (under.key == self.key) ||
                            missesBox(under.triangle, pMinX, pMaxX, pMinY, pMaxY))
                        {
                            return;
                        }

                        for (uint32_t j = 0; j < 4; j++) {
                            if (inside(under.triangle, px[j], py[j]) && (std::abs(planeDepth(under, px[j], py[j]) - pz[j]) <= 2.0f * self.slope)) {
                                self.layer = under.layer + 1;
                                break;
                            }
                        }
                    };

                    constexpr uint32_t MaxUnders = 64;
                    uint32_t unders[MaxUnders];
                    uint32_t underCount = 0;
                    bool tooMany = false;
                    for (uint32_t corner : c) {
                        corners.forEachInCall(corner, [&](uint32_t underIndex) {
                            for (uint32_t u = 0; u < underCount; u++) {
                                if (unders[u] == underIndex) {
                                    return;
                                }
                            }

                            if (underCount < MaxUnders) {
                                unders[underCount++] = underIndex;
                            }
                            else {
                                tooMany = true;
                            }
                        });
                    }

                    if (tooMany) {
                        for (uint32_t corner : c) {
                            corners.forEachInCall(corner, [&](uint32_t underIndex) { liesOver(callTriangles[underIndex]); });
                        }
                    }
                    else {
                        for (uint32_t u = 0; u < underCount; u++) {
                            const CallTriangle &under = callTriangles[unders[u]];
                            int32_t ownCorner = -1, underCorner = -1;
                            uint32_t sharedCorners = 0;
                            for (uint32_t j = 0; j < 3; j++) {
                                const bool selfShares = (c[j] == under.c[0]) || (c[j] == under.c[1]) || (c[j] == under.c[2]);
                                const bool underShares = (under.c[j] == c[0]) || (under.c[j] == c[1]) || (under.c[j] == c[2]);
                                sharedCorners += selfShares ? 1 : 0;
                                ownCorner = selfShares ? ownCorner : int32_t(j);
                                underCorner = underShares ? underCorner : int32_t(j);
                            }

                            if ((sharedCorners == 2) && (ownCorner >= 0) && (underCorner >= 0) && self.inFront && under.inFront) {
                                const uint32_t a = (ownCorner + 1) % 3, b = (ownCorner + 2) % 3;
                                const float *x = self.triangle.x, *y = self.triangle.y;
                                const float ownSide = side(x[a], y[a], x[b], y[b], x[ownCorner], y[ownCorner]);
                                const float underSide = side(x[a], y[a], x[b], y[b], under.triangle.x[underCorner], under.triangle.y[underCorner]);
                                if (((ownSide > 0.0f) && (underSide < 0.0f)) || ((ownSide < 0.0f) && (underSide > 0.0f))) {
                                    continue;
                                }
                            }

                            liesOver(under);
                        }
                    }
                }

                maxLayer = std::max(maxLayer, self.layer);
                for (uint32_t corner : c) {
                    corners.addToCall(corner, uint32_t(callTriangles.size()));
                }

                callTriangles.push_back(self);
                callLayers.push_back(self.layer);

                // A triangle that meets the earlier layer at a corner may lie over it, and its depth slope counts toward
                // how much nearer: the triangles of a layer with more corners than the other lie over it with one or two
                // corners of their own.
                if (!corners.inPair(c[0]) && !corners.inPair(c[1]) && !corners.inPair(c[2])) {
                    continue;
                }

                // The same three corners drawn before are in the list of any one of them.
                bool drawnBefore = false;
                corners.forEachInPair(corners.inPair(c[0]) ? c[0] : (corners.inPair(c[1]) ? c[1] : c[2]), [&](uint32_t t) {
                    drawnBefore = drawnBefore || (triangleKeys[t] == self.key);
                });

                if (!drawnBefore) {
                    // It lies over an earlier triangle it shares a corner with where a point inside it, its middle or one
                    // nearer a corner, is inside that triangle: one laid beside earlier triangles only meets them. One
                    // that could raise neither overlays nor underDepth isn't tested.
                    for (uint32_t corner : c) {
                        corners.forEachInPair(corner, [&](uint32_t underIndex) {
                            const Triangle &under = triangles[underIndex];
                            if ((overlays && (under.overlayDepth <= underDepth)) || missesBox(under, pMinX, pMaxX, pMinY, pMaxY)) {
                                return;
                            }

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
                for (uint32_t t = 0; t < uint32_t(callLayers.size()); t++) {
                    const float depth = layerOverlayDepth(overlayDepth, callLayers[t], layerDepth);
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
                    for (uint32_t j = 0; j < 3; j++) {
                        corners.addToPair(self.c[j], uint32_t(triangles.size()));
                    }

                    Triangle triangle = self.triangle;
                    triangle.overlayDepth = layerOverlayDepth(overlayDepth, self.layer, layerDepth);
                    triangles.push_back(triangle);
                    triangleKeys.push_back(self.key);
                }

                corners.endCall();
            }

            return overlayDepth;
        }

        // Whether it still holds another pair's triangles, or an earlier present's, until reset() is called.
        bool stale = false;

        // Forgets every triangle, for a pair drawn again from its first call. The containers keep their memory, and the
        // corner table as many slots as it had, so a frame's corners are not moved again each time they double.
        void reset() {
            callTriangles.clear();
            corners.clear();
            triangles.clear();
            triangleKeys.clear();
            stale = false;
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
                if (overlays.stale || (drawn > cursor)) {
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

        // The triangles and corners of the pair begun last, as far as it has drawn (its drawn): marked stale as each pair
        // begins, and emptied only when it draws a call it has not kept, as they keep their memory. A pair whose calls all
        // match its kept ones never reads them.
        CoplanarOverlays overlays;
        std::vector<CoplanarOverlays::Run> replayRuns;

        // A workload still being recorded has no id yet (0) and grows between draws (the framebuffers State draws to
        // RDRAM): its pairs are worked out each time, in this one, never kept.
        CoplanarOverlayPair unrecorded;

        // The pair a workload's framebuffer pair is drawn with, from its first call: the one kept for it, or else the
        // least lately used one, forgotten.
        CoplanarOverlayPair &begin(uint64_t workloadId, uint32_t fbPairIndex) {
            CoplanarOverlayPair &pair = beginPair(workloadId, fbPairIndex);
            overlays.stale = true;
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
