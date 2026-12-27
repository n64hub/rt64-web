//
// RT64
//

#include "rt64_framebuffer_manager.h"

#include <cassert>
#include <algorithm>

#include "xxHash/xxh3.h"

#include "common/rt64_common.h"
#include "gbi/rt64_f3d.h"
#include "hle/rt64_rdp.h"
#include "render/rt64_render_target.h"
#include "render/rt64_render_worker.h"

namespace RT64 {
    static void fixSizeToMultiple(uint32_t &width, uint32_t &height) {
        const uint32_t SizeMultiple = 32;
        width = ((width + SizeMultiple - 1) / SizeMultiple) * SizeMultiple;
        height = ((height + SizeMultiple - 1) / SizeMultiple) * SizeMultiple;
    }

    // FramebufferManager

    FramebufferManager::FramebufferManager() {
        writeTimestamp = 0;
    }

    FramebufferManager::~FramebufferManager() {}

    Framebuffer &FramebufferManager::get(uint32_t address, uint8_t siz, uint32_t width, uint32_t height) {
        auto &fb = framebuffers[address];
        fb.widthChanged = (fb.width != width);
        fb.sizChanged = (fb.siz != siz);

        if (fb.widthChanged || fb.sizChanged) {
            fb.maxHeight = height;
            fb.readHeight = 0;
            fb.drawnHeight = height;
        }
        else {
            fb.maxHeight = std::max(fb.maxHeight, height);
            fb.drawnHeight = std::max(fb.drawnHeight, height);
        }

        fb.height = fb.maxHeight;
        fb.siz = siz;
        fb.width = width;
        fb.addressStart = address;
        fb.addressEnd = fb.addressStart + fb.imageRowBytes(width) * fb.height;
        return fb;
    }

    Framebuffer *FramebufferManager::find(uint32_t address) const {
        auto it = framebuffers.find(address);
        if (it != framebuffers.end()) {
            return const_cast<Framebuffer *>(&it->second);
        }
        else {
            return nullptr;
        }
    }

    uint32_t FramebufferManager::shownAddress(const VI &vi) const {
        // VI::fbAddress() takes the origin to be a row or two into the framebuffer, as libultra's VI modes put it. A game
        // with a VI mode of its own can put it at the framebuffer's start (Turok 2's high resolution modes, Turok 3's),
        // and then the address is a row before any framebuffer the game drew. The origin names the framebuffer then,
        // where one of the VI's width and size is there and none is at the estimate. Everything that matches the VI to a
        // framebuffer goes by it: the present, which otherwise found none and showed the VI's RAM at 1x and 4:3, the
        // framebuffers the present can skip to and interpolate, early presents, the CPU's writes to the shown framebuffer,
        // and with RT64_GAME_FRAME_WORKLOADS the present a game frame ends at, which no workload drew otherwise, so each
        // was held to its limit and four of the game's frames were shown as one.
        const uint32_t estimate = vi.fbAddress();
        if ((estimate != vi.origin) && (find(estimate) == nullptr)) {
            const Framebuffer *atOrigin = find(vi.origin);
            if ((atOrigin != nullptr) && (atOrigin->width == vi.fbSize().x) && (atOrigin->siz == vi.fbSiz())) {
                return vi.origin;
            }
        }

        return estimate;
    }

    hlslpp::uint2 FramebufferManager::shownSize(const VI &vi) const {
        // VI::fbSize() estimates the framebuffer's height from the VI's lines alone: the lines, two rows more and a
        // multiple of four, for libultra's modes' origin a row in and a row left at the end for filtering. A game with a
        // VI mode of its own can draw fewer: Turok 3's shows 220.5 lines of a 284-wide framebuffer it draws 222 rows of,
        // estimated as 224, and the present spread all 224 across the window, so the two rows it never drew were a black
        // strip along the bottom (6 rows of a 720-row window). The height is the rows the shown framebuffer has been drawn
        // to, never more than the estimate nor fewer than the VI's own lines, so a framebuffer drawn only partway down
        // keeps the black a console shows below it. The resolution scale and the aspect ratio go by it too (the
        // workload's viFbSize), or under Expand the present would letterbox the two rows' difference. A game that draws
        // its framebuffer to the estimate, as nearly every one does, keeps it.
        VI estimated = vi;
        estimated.shownHeight = 0;
        hlslpp::uint2 size = estimated.fbSize();
        const Framebuffer *fb = find(shownAddress(vi));
        if ((size.y > 0) && (fb != nullptr) && (fb->width == size.x) && (fb->siz == vi.fbSiz()) && (fb->drawnHeight > 0)) {
            const float lines = float(vi.vRegion.vEnd - vi.vRegion.vStart) / (2.0f * vi.yScaleFloat() * (float(size.x) / float(vi.width)));
            const uint32_t estimate = size.y;
            const uint32_t viLines = std::min(uint32_t(std::ceil(lines)), estimate);
            size.y = std::clamp(fb->drawnHeight, viLines, estimate);
        }

        return size;
    }

    Framebuffer *FramebufferManager::findMostRecentContaining(uint32_t addressStart, uint32_t addressEnd) {
        Framebuffer *mostRecent = nullptr;
        auto it = framebuffers.begin();
        while (it != framebuffers.end()) {
            if (it->second.overlaps(addressStart, addressEnd)) {
                if (mostRecent != nullptr) {
                    // Prioritize FBs with newer timestamps.
                    if (it->second.lastWriteTimestamp >= mostRecent->lastWriteTimestamp) {
                        mostRecent = &it->second;
                    }
                    // Prioritize FBs that fully contain the range.
                    else if ((it->second.lastWriteTimestamp == mostRecent->lastWriteTimestamp) && (it->second.contains(addressStart, addressEnd) && !mostRecent->contains(addressStart, addressEnd))) {
                        mostRecent = &it->second;
                    }
                }
                else {
                    mostRecent = &it->second;
                }
            }

            it++;
        }

        return mostRecent;
    }

    void FramebufferManager::writeChanges(RenderWorker *renderWorker, const FramebufferChangePool &fbChangePool, const FramebufferOperation &op,
        RenderTargetManager &targetManager, const ShaderLibrary *shaderLibrary)
    {
        auto it = framebuffers.find(op.writeChanges.address);
        if ((it != framebuffers.end()) && (it->second.lastWriteType != Framebuffer::Type::None)) {
            const FramebufferChange *fbChange = fbChangePool.get(op.writeChanges.id);
            assert(fbChange != nullptr);
            RenderTargetKey targetKey(it->second.addressStart, it->second.width, it->second.siz, it->second.lastWriteType);
            RenderTarget &target = targetManager.get(targetKey);
            if (!target.isEmpty()) {
                target.copyFromChanges(renderWorker, *fbChange, it->second.width, it->second.height, 0, shaderLibrary);
            }
        }
    }

    void FramebufferManager::createTileCopySetup(RenderWorker *renderWorker, const FramebufferOperation &op, hlslpp::float2 resolutionScale, RenderTargetManager &targetManager, std::unordered_set<RenderTarget *> *resizedTargets) {
        TileCopy &tileCopy = tileCopies[op.createTileCopy.id];
        auto fbIt = framebuffers.find(op.createTileCopy.address);
        if (fbIt == framebuffers.end()) {
            tileCopy.ignore = true;
            return;
        }

        const FramebufferTile &fbTile = op.createTileCopy.fbTile;
        const uint32_t tileWidth = std::clamp<long>(lround((fbTile.right - fbTile.left) * resolutionScale.x), 1L, RenderTarget::MaxDimension);
        const uint32_t tileHeight = std::clamp<long>(lround((fbTile.bottom - fbTile.top) * resolutionScale.y), 1L, RenderTarget::MaxDimension);
        tileCopy.id = op.createTileCopy.id;
        tileCopy.address = op.createTileCopy.address;
        tileCopy.usedWidth = tileWidth;
        tileCopy.usedHeight = tileHeight;
        tileCopy.left = std::clamp<long>(lround(fbTile.left * resolutionScale.x), 0, RenderTarget::MaxDimension);
        tileCopy.top = std::clamp<long>(lround(fbTile.top * resolutionScale.y), 0, RenderTarget::MaxDimension);
        tileCopy.ulScaleS = true;
        tileCopy.ulScaleS = true;
        tileCopy.texelShift = { 0, 0 };
        tileCopy.texelMask = { UINT_MAX, UINT_MAX };
        tileCopy.ditherOffset = { tileCopy.left, tileCopy.top };
        tileCopy.ditherPattern = op.createTileCopy.fbTile.ditherPattern;
        tileCopy.readColorFromStorage = false;
        tileCopy.readDepthFromStorage = false;
        tileCopy.ignore = false;

        const bool insufficientSize = (tileCopy.textureWidth < tileWidth) || (tileCopy.textureHeight < tileHeight);
        if (insufficientSize) {
            tileCopy.framebuffer.reset();
            tileCopy.texture.reset();
        }

        if (tileCopy.texture == nullptr) {
            tileCopy.textureWidth = tileWidth;
            tileCopy.textureHeight = tileHeight;
            fixSizeToMultiple(tileCopy.textureWidth, tileCopy.textureHeight);

            RenderTextureFlags textureFlags = RenderTextureFlag::STORAGE | RenderTextureFlag::UNORDERED_ACCESS;
            textureFlags |= RenderTextureFlag::RENDER_TARGET;

            const RenderTextureDesc textureDesc = RenderTextureDesc::Texture2D(tileCopy.textureWidth, tileCopy.textureHeight, 1, RenderTarget::colorBufferFormat(targetManager.usesHDR), textureFlags);
            tileCopy.texture = renderWorker->device->createTexture(textureDesc);
            tileCopy.needsDiscard = true;
        }

        if (tileCopy.framebuffer == nullptr) {
            const RenderTexture *framebufferTexture = tileCopy.texture.get();
            tileCopy.framebuffer = renderWorker->device->createFramebuffer(RenderFramebufferDesc(&framebufferTexture, 1));
        }

        RenderTargetKey colorTargetKey(fbIt->second.addressStart, fbIt->second.width, fbIt->second.siz, Framebuffer::Type::Color);
        RenderTarget &colorTarget = targetManager.get(colorTargetKey);
        uint32_t rtWidth, rtHeight, rtMisalignX;
        RenderTarget::computeScaledSize(fbIt->second.width, fbIt->second.height, resolutionScale, rtWidth, rtHeight, rtMisalignX);
        if (colorTarget.resize(renderWorker, rtWidth, rtHeight)) {
            assert(resizedTargets != nullptr);
            colorTarget.resolutionScale = resolutionScale;
            resizedTargets->emplace(&colorTarget);
            tileCopy.readColorFromStorage = true;
        }

        if (fbIt->second.everUsedAsDepth) {
            RenderTargetKey depthTargetKey(fbIt->second.addressStart, fbIt->second.width, fbIt->second.siz, Framebuffer::Type::Depth);
            RenderTarget &depthTarget = targetManager.get(depthTargetKey);
            if (depthTarget.resize(renderWorker, rtWidth, rtHeight)) {
                assert(resizedTargets != nullptr);
                resizedTargets->emplace(&depthTarget);
                depthTarget.resolutionScale = resolutionScale;
                tileCopy.readDepthFromStorage = true;
            }
        }
    }

    void FramebufferManager::createTileCopyRecord(RenderWorker *renderWorker, const FramebufferOperation &op, const FramebufferStorage &fbStorage,
        RenderTargetManager &targetManager, const hlslpp::float2 resolutionScale, uint32_t maxFbPairIndex, CommandListCopies &cmdListCopies,
        CommandListDiscards &cmdListDiscards, const ShaderLibrary *shaderLibrary)
    {
        // Texture for tile copy must exist.
        TileCopy &tileCopy = tileCopies[op.createTileCopy.id];
        if (tileCopy.ignore) {
            return;
        }

        auto fbIt = framebuffers.find(op.createTileCopy.address);
        assert(fbIt != framebuffers.end());
        RenderTargetKey colorTargetKey(fbIt->second.addressStart, fbIt->second.width, fbIt->second.siz, Framebuffer::Type::Color);
        RenderTarget &colorTarget = targetManager.get(colorTargetKey);
        if (tileCopy.readColorFromStorage) {
            colorTarget.clearColorTarget(renderWorker);
            FramebufferChange *fbChange = fbIt->second.readChangeFromStorage(renderWorker, fbStorage, scratchChangePool, Framebuffer::Type::Color, fbIt->second.lastWriteFmt, maxFbPairIndex, 0, fbIt->second.height, shaderLibrary);
            if (fbChange != nullptr) {
                colorTarget.copyFromChanges(renderWorker, *fbChange, fbIt->second.width, fbIt->second.height, 0, shaderLibrary);
            }
        }

        // Copy from depth target if the last write was a depth buffer.
        if (fbIt->second.lastWriteType == Framebuffer::Type::Depth) {
            RenderTargetKey depthTargetKey(fbIt->second.addressStart, fbIt->second.width, fbIt->second.siz, Framebuffer::Type::Depth);
            RenderTarget &depthTarget = targetManager.get(depthTargetKey);
            if (tileCopy.readDepthFromStorage) {
                depthTarget.clearDepthTarget(renderWorker);
                FramebufferChange *fbChange = fbIt->second.readChangeFromStorage(renderWorker, fbStorage, scratchChangePool, Framebuffer::Type::Depth, fbIt->second.lastWriteFmt, maxFbPairIndex, 0, fbIt->second.height, shaderLibrary);
                if (fbChange != nullptr) {
                    depthTarget.copyFromChanges(renderWorker, *fbChange, fbIt->second.width, fbIt->second.height, 0, shaderLibrary);
                }
            }

            const FixedRect &r = fbIt->second.lastWriteRect;
            colorTarget.copyFromTarget(renderWorker, &depthTarget, r.left(false), r.top(false), r.width(false, true), r.height(false, true), shaderLibrary);
            fbIt->second.discardLastWrite();
        }

        // A tile that will be read as IA8 takes a multisampled target's first sample as it is, in a draw of its own (recordOperations).
        if (colorTarget.usesResolve() && (fbIt->second.siz == G_IM_SIZ_8b) && (cmdListCopies.tilesReadAsIA8.find(op.createTileCopy.id) != cmdListCopies.tilesReadAsIA8.end())) {
            if (tileCopy.needsDiscard) {
                cmdListDiscards.cmdListDiscards.emplace_back(tileCopy.texture.get());
                tileCopy.needsDiscard = false;
            }

            if (colorTarget.textureResolveDescSet == nullptr) {
                colorTarget.textureResolveDescSet = std::make_unique<TextureCopyDescriptorSet>(renderWorker->device);
                colorTarget.textureResolveDescSet->setTexture(colorTarget.textureResolveDescSet->gInput, colorTarget.texture.get(), RenderTextureLayout::SHADER_READ, colorTarget.textureView.get());
            }

            assert(tileCopy.framebuffer != nullptr);
            const uint32_t sampleRight = std::min(tileCopy.left + tileCopy.usedWidth, static_cast<uint32_t>(colorTarget.width));
            const uint32_t sampleBottom = std::min(tileCopy.top + tileCopy.usedHeight, static_cast<uint32_t>(colorTarget.height));
            CommandListCopyRegion sampleRegion = {};
            sampleRegion.srcTexture = colorTarget.texture.get();
            sampleRegion.dstTexture = tileCopy.texture.get();
            sampleRegion.dstFramebuffer = tileCopy.framebuffer.get();
            sampleRegion.descriptorSet = colorTarget.textureResolveDescSet->get();
            sampleRegion.pushConstants.uvScroll = { float(tileCopy.left), float(tileCopy.top) };
            sampleRegion.pushConstants.uvScale = { float(sampleRight - tileCopy.left), float(sampleBottom - tileCopy.top) };
            cmdListCopies.sampleRegions.push_back(sampleRegion);
            cmdListCopies.sampleRegionTargets.insert(&colorTarget);
            return;
        }

        // Resolve the target if necessary.
        colorTarget.resolveTarget(renderWorker, shaderLibrary);

        cmdListCopies.copyRegionTargets.insert(&colorTarget);

        const uint32_t srcRight = std::min(tileCopy.left + tileCopy.usedWidth, static_cast<uint32_t>(colorTarget.width));
        const uint32_t srcBottom = std::min(tileCopy.top + tileCopy.usedHeight, static_cast<uint32_t>(colorTarget.height));
        CommandListCopyRegion copyRegion = {};
        copyRegion.srcTexture = colorTarget.getResolvedTexture();
        copyRegion.dstTexture = tileCopy.texture.get();

        if (tileCopy.needsDiscard) {
            cmdListDiscards.cmdListDiscards.emplace_back(tileCopy.texture.get());
            tileCopy.needsDiscard = false;
        }

        if (colorTarget.textureCopyDescSet == nullptr) {
            colorTarget.textureCopyDescSet = std::make_unique<TextureCopyDescriptorSet>(renderWorker->device);
            colorTarget.textureCopyDescSet->setTexture(colorTarget.textureCopyDescSet->gInput, colorTarget.getResolvedTexture(), RenderTextureLayout::SHADER_READ, colorTarget.getResolvedTextureView());
        }

        assert(tileCopy.framebuffer != nullptr);
        copyRegion.dstFramebuffer = tileCopy.framebuffer.get();
        copyRegion.descriptorSet = colorTarget.textureCopyDescSet->get();
        copyRegion.pushConstants.uvScroll = { float(tileCopy.left), float(tileCopy.top) };
        copyRegion.pushConstants.uvScale = { float(srcRight - tileCopy.left), float(srcBottom - tileCopy.top) };
        cmdListCopies.cmdListCopyRegions.push_back(copyRegion);
    }

    void FramebufferManager::reinterpretTileSetup(RenderWorker *renderWorker, const FramebufferOperation &op, hlslpp::float2 resolutionScale, bool usesHDR) {
        assert(tileCopies.find(op.reinterpretTile.srcId) != tileCopies.end());

        // Source tile must exist.
        TileCopy &srcTile = tileCopies[op.reinterpretTile.srcId];
        if (srcTile.texture == nullptr) {
            srcTile.ignore = true;
            return;
        }

        uint32_t dstTileWidth = srcTile.usedWidth;
        uint32_t dstTileHeight = srcTile.usedHeight;

        // Shrink the tile's width.
        float sampleScale = 1.0f;
        if (op.reinterpretTile.dstSiz > op.reinterpretTile.srcSiz) {
            uint8_t sizDifference = op.reinterpretTile.dstSiz - op.reinterpretTile.srcSiz;
            dstTileWidth >>= sizDifference;
            sampleScale = 1.0f * (1 << sizDifference);
        }
        // Expand the tile's width.
        else if (op.reinterpretTile.dstSiz < op.reinterpretTile.srcSiz) {
            uint8_t sizDifference = op.reinterpretTile.srcSiz - op.reinterpretTile.dstSiz;
            dstTileWidth <<= sizDifference;
            sampleScale = 1.0f / (1 << sizDifference);
        }

        dstTileWidth = std::clamp<long>(dstTileWidth, 1L, RenderTarget::MaxDimension);
        dstTileHeight = std::clamp<long>(dstTileHeight, 1L, RenderTarget::MaxDimension);

        TileCopy &dstTile = tileCopies[op.reinterpretTile.dstId];
        dstTile.id = op.reinterpretTile.dstId;
        dstTile.ulScaleS = op.reinterpretTile.ulScaleS;
        dstTile.ulScaleS = op.reinterpretTile.ulScaleS;
        dstTile.texelShift = op.reinterpretTile.texelShift;
        dstTile.texelMask = op.reinterpretTile.texelMask;
        dstTile.usedWidth = dstTileWidth;
        dstTile.usedHeight = dstTileHeight;
        dstTile.sampleScale = sampleScale;
        dstTile.ditherOffset = srcTile.ditherOffset;
        dstTile.ditherPattern = srcTile.ditherPattern;
        srcTile.ignore = false;

        const bool insufficientSize = (dstTile.textureWidth < dstTileWidth) || (dstTile.textureHeight < dstTileHeight);
        if (insufficientSize) {
            dstTile.framebuffer.reset();
            dstTile.texture.reset();
        }

        if (dstTile.texture == nullptr) {
            dstTile.textureWidth = dstTileWidth;
            dstTile.textureHeight = dstTileHeight;
            fixSizeToMultiple(dstTile.textureWidth, dstTile.textureHeight);

            RenderTextureFlags textureFlags = RenderTextureFlag::STORAGE | RenderTextureFlag::UNORDERED_ACCESS;
            textureFlags |= RenderTextureFlag::RENDER_TARGET;

            const RenderTextureDesc textureDesc = RenderTextureDesc::Texture2D(dstTile.textureWidth, dstTile.textureHeight, 1, RenderTarget::colorBufferFormat(usesHDR), textureFlags);
            dstTile.texture = renderWorker->device->createTexture(textureDesc);
            dstTile.needsDiscard = true;
        }
    }

    void FramebufferManager::reinterpretTileRecord(RenderWorker *renderWorker, const FramebufferOperation &op, TextureCache &textureCache, hlslpp::float2 resolutionScale,
        uint64_t submissionFrame, bool usesHDR, CommandListReinterpretations &cmdListReinterpretations, CommandListDiscards &cmdListDiscards)
    {
        assert(tileCopies.find(op.reinterpretTile.srcId) != tileCopies.end());

        TileCopy &srcTile = tileCopies[op.reinterpretTile.srcId];
        if (srcTile.ignore) {
            return;
        }

        TileCopy &dstTile = tileCopies[op.reinterpretTile.dstId];
        const uint32_t index = uint32_t(cmdListReinterpretations.cmdListDispatches.size());
        CommandListReinterpretDispatch dispatch;
        auto &c = dispatch.reinterpretCB;
        c.resolution.x = dstTile.usedWidth;
        c.resolution.y = dstTile.usedHeight;
        c.sampleScale = dstTile.sampleScale;
        c.srcSiz = op.reinterpretTile.srcSiz;
        c.srcFmt = op.reinterpretTile.srcFmt;
        c.dstSiz = op.reinterpretTile.dstSiz;
        c.dstFmt = op.reinterpretTile.dstFmt;
        c.tlutFormat = (op.reinterpretTile.tlutHash != 0) ? (op.reinterpretTile.tlutFormat + 1) : 0;
        c.ditherOffset = dstTile.ditherOffset;
        c.ditherPattern = dstTile.ditherPattern;
        c.ditherRandomSeed = uint32_t(writeTimestamp) + op.reinterpretTile.dstId;
        c.usesHDR = usesHDR;
        dispatch.srcTexture = srcTile.texture.get();
        dispatch.dstTexture = dstTile.texture.get();

        if (dstTile.needsDiscard) {
            cmdListDiscards.cmdListDiscards.emplace_back(dstTile.texture.get());
            dstTile.needsDiscard = false;
        }

        // Assert for known reinterpretation cases only that are currently supported by the shader.
        assert("Unimplemented reinterpretation logic." && (
            ((c.srcFmt == G_IM_FMT_RGBA) && (c.srcSiz == G_IM_SIZ_16b) && (c.dstSiz == G_IM_SIZ_8b) && (c.tlutFormat > 0)) ||
            ((c.srcSiz == G_IM_SIZ_8b) && ((c.dstFmt == G_IM_FMT_CI) || (c.dstFmt == G_IM_FMT_I) || (c.dstFmt == G_IM_FMT_IA)) && (c.dstSiz == G_IM_SIZ_8b) && (c.tlutFormat == 0)) ||
            ((c.srcFmt == G_IM_FMT_RGBA) && (c.srcSiz == G_IM_SIZ_16b) && (c.dstFmt == G_IM_FMT_IA) && (c.dstSiz == G_IM_SIZ_16b))
            ));

        while (descriptorReinterpretSetsCount >= descriptorReinterpretSets.size()) {
            descriptorReinterpretSets.emplace_back();
        }

        std::unique_ptr<ReinterpretDescriptorSet> &reinterpretSet = descriptorReinterpretSets[descriptorReinterpretSetsCount];
        descriptorReinterpretSetsCount++;

        if (reinterpretSet == nullptr) {
            reinterpretSet = std::make_unique<ReinterpretDescriptorSet>(renderWorker->device);
        }

        reinterpretSet->setTexture(reinterpretSet->gInputColor, dispatch.srcTexture, RenderTextureLayout::SHADER_READ);
        reinterpretSet->setTexture(reinterpretSet->gOutput, dispatch.dstTexture, RenderTextureLayout::GENERAL);

        // Search the texture cache for the TLUT if it's required.
        if (op.reinterpretTile.tlutHash > 0) {
            uint32_t textureIndex;
            if (textureCache.useTexture(op.reinterpretTile.tlutHash, submissionFrame, textureIndex)) {
                const Texture *cacheTexture = textureCache.getTexture(textureIndex);
                assert(cacheTexture != nullptr);
                reinterpretSet->setTexture(reinterpretSet->gInputTLUT, cacheTexture->tmem.get(), RenderTextureLayout::SHADER_READ);
            }
            else {
                assert(false && "Unable to find TLUT required for reintepretation on the texture cache.");
            }
        }
        else {
            if (dummyTLUTTexture == nullptr) {
                dummyTLUTTexture = renderWorker->device->createTexture(RenderTextureDesc::Texture1D(4, 1, RenderFormat::R8_UINT));
                renderWorker->commandList->barriers(RenderBarrierStage::COMPUTE, RenderTextureBarrier(dummyTLUTTexture.get(), RenderTextureLayout::SHADER_READ));
            }

            reinterpretSet->setTexture(reinterpretSet->gInputTLUT, dummyTLUTTexture.get(), RenderTextureLayout::SHADER_READ);
        }

        dispatch.descriptorSet = reinterpretSet->get();
        cmdListReinterpretations.cmdListDispatches.emplace_back(dispatch);
    }

    bool FramebufferManager::makeFramebufferTile(Framebuffer *fb, uint32_t addressStart, uint32_t addressEnd, uint32_t lineWidth, uint32_t tileHeight, FramebufferTile &outTile, bool RGBA32) {
        assert(fb != nullptr);

        // We need to figure out the best fitting tile from the address range specified and the TMEM Regions this tile must be stored on.
        // The tile width and height parameters won't be 0 on load tile operations. They will however be 0 on load block operations.

        // If the starting address is lower than the framebuffer address, we move a row one by one according to the stride specified of the original image width.
        uint32_t tileRowStart = 0;
        uint32_t fbStride = fb->imageRowBytes(fb->width);
        while (addressStart < fb->addressStart) {
            addressStart += fbStride;
            tileRowStart++;
        }

        // We went over the allowed address range, a tile copy is impossible.
        if (addressStart >= fb->addressEnd) {
            return false;
        }

        // Disallow the tile copy if the end address ended up below the starting address.
        const uint32_t minEndAddress = std::min(addressEnd, fb->addressEnd);
        if (minEndAddress <= addressStart) {
            return false;
        }

        // Figure out how many rows we could possibly given the current address range.
        const uint32_t fbBytes = minEndAddress - fb->addressStart;
        const uint32_t fbMinRow = (addressStart - fb->addressStart) / fbStride;
        const uint32_t fbMaxRow = (fbBytes / fbStride) + (((fbBytes % fbStride) > 0) ? 1 : 0);

        // Relative offset of the image start to the framebuffer start.
        const uint32_t offset = addressStart - fb->addressStart;

        // This will be the same size for 4 and 8 bit formats: one byte, which holds two pixels of a 4-bit one (pixelShift).
        const uint32_t pixelSize = std::max(1U << fb->siz >> 1, 1U);

        // The offset is not aligned to the pixel size. It's not possible to make a direct copy.
        if ((offset % pixelSize) != 0) {
            return false;
        }

        // Figure out where the upper left coordinate of the tile is inside the framebuffer.
        const uint32_t rowBytes = fb->imageRowBytes(fb->width);
        const uint32_t row = offset / rowBytes;
        const uint32_t rowOffset = offset % rowBytes;
        const uint32_t pixelShift = (fb->siz == G_IM_SIZ_4b) ? 1 : 0;
        outTile.left = (rowOffset / pixelSize) << pixelShift;
        outTile.top = row;

        // Line width is defined.
        if (lineWidth > 0) {
            outTile.right = outTile.left + lineWidth;
        }
        // Figure it out from the framebuffer instead.
        else {
            const uint32_t rowRightPixels = ((rowBytes - rowOffset) / pixelSize) << pixelShift;
            outTile.right = outTile.left + rowRightPixels;

#       if defined(__EMSCRIPTEN__)
            // A block that ends before its row does holds only the pixels it loaded, so its tile ends there too: one
            // that ran to the row's end was wider than the row loaded in TMEM, and FramebufferManager::checkRowTileCopy
            // turns those down. Perfect Dark's IR scanner draws a row crossing its lens as three pieces, each loaded
            // alone, and the two that end before the row's end each waited for the framebuffer in RAM.
            const uint32_t loadedPixels = ((addressEnd - addressStart) / pixelSize) << pixelShift;
            outTile.right = outTile.left + std::min(rowRightPixels, loadedPixels);
#       endif
        }

        // Tile height is defined.
        if (tileHeight > 0) {
            outTile.bottom = outTile.top + tileHeight;
        }
        else {
            const uint32_t rowEnd = std::max((addressEnd - addressStart) / rowBytes, 1U);
            outTile.bottom = outTile.top + rowEnd;

            // Invalidate the tile if this is a loadBlock operation, more than one row is being loaded
            // and the offset is not perfectly aligned with a row.
            const bool fromLoadBlock = (tileHeight == 0);
            const bool multipleRows = (rowEnd > 1);
            const bool misalignedRow = (rowOffset > 0);
            if (fromLoadBlock && multipleRows && misalignedRow) {
                return false;
            }
        }

        // Clamp the tile to the framebuffer's dimensions and the image row ranges found.
        outTile.top = std::max(outTile.top, fbMinRow);
        outTile.right = std::min(outTile.right, fb->width);
        outTile.bottom = std::min(outTile.bottom, fb->height);
        outTile.bottom = std::min(outTile.bottom, fbMaxRow);

        // Invalid tile.
        if ((outTile.bottom <= outTile.top) || (outTile.right <= outTile.left)) {
            return false;
        }

        // Define the tile.
        outTile.lineWidth = (lineWidth > 0) ? lineWidth : (outTile.right - outTile.left);
        outTile.address = fb->addressStart;
        outTile.siz = fb->siz;
        outTile.fmt = fb->lastWriteFmt;
        outTile.ditherPattern = fb->bestDitherPattern();

        return true;
    }

    FramebufferOperation FramebufferManager::makeTileCopyTMEM(uint64_t dstTileId, const FramebufferTile &fbTile) {
        FramebufferOperation op;
        op.type = FramebufferOperation::Type::CreateTileCopy;
        op.createTileCopy.id = dstTileId;
        op.createTileCopy.address = fbTile.address;
        op.createTileCopy.fbTile = fbTile;
        return op;
    }

    FramebufferOperation FramebufferManager::makeTileReintepretation(uint64_t srcTileId, uint8_t srcSiz, uint8_t srcFmt, uint64_t dstTileId, uint8_t dstSiz, uint8_t dstFmt,
        bool ulScaleS, bool ulScaleT, interop::uint2 texelShift, interop::uint2 texelMask, uint64_t tlutHash, uint32_t tlutFormat)
    {
        FramebufferOperation op;
        op.type = FramebufferOperation::Type::ReinterpretTile;
        op.reinterpretTile.srcId = srcTileId;
        op.reinterpretTile.srcSiz = srcSiz;
        op.reinterpretTile.srcFmt = srcFmt;
        op.reinterpretTile.dstId = dstTileId;
        op.reinterpretTile.dstSiz = dstSiz;
        op.reinterpretTile.dstFmt = dstFmt;
        op.reinterpretTile.ulScaleS = ulScaleS;
        op.reinterpretTile.ulScaleT = ulScaleT;
        op.reinterpretTile.texelShift = texelShift;
        op.reinterpretTile.texelMask = texelMask;
        op.reinterpretTile.tlutHash = tlutHash;
        op.reinterpretTile.tlutFormat = tlutFormat;
        return op;
    }

    void FramebufferManager::insertRegionsTMEM(uint32_t addressStart, uint32_t tmemStart, uint32_t tmemWords, uint32_t tmemMask, bool RGBA32, bool syncRequired, std::vector<RegionIterator> *resultRegions) {
        if (resultRegions != nullptr) {
            resultRegions->clear();
        }

        auto insertRegions = [&](bool upperTMEM) {
            RegionTMEM newRegion = { };
            newRegion.fbTile.address = addressStart;
            newRegion.syncRequired = syncRequired;

            const uint32_t tmemAdd = upperTMEM ? (RDP_TMEM_WORDS >> 1) : 0;
            const uint32_t byteShift = RGBA32 ? 4 : 3;
            uint32_t tmemEnd = (tmemStart & tmemMask) + tmemWords;
            const uint32_t tmemBarrier = tmemEnd;
            uint32_t tmemCursor = tmemEnd;
            uint32_t wordsLeft = tmemWords;
            while (wordsLeft > 0) {
                if ((tmemCursor > tmemBarrier) && ((tmemCursor - tmemBarrier) > wordsLeft)) {
                    wordsLeft -= (tmemCursor - tmemBarrier);
                    newRegion.tmemStart = tmemBarrier;
                    newRegion.tmemEnd = tmemCursor + tmemAdd;
                    wordsLeft = 0;
                }
                else if (wordsLeft > tmemCursor) {
                    wordsLeft -= tmemCursor;
                    newRegion.tmemStart = tmemAdd;
                    newRegion.tmemEnd = tmemCursor + tmemAdd;
                    tmemCursor = (tmemMask + 1);
                }
                else {
                    tmemCursor -= wordsLeft;
                    newRegion.tmemStart = tmemCursor + tmemAdd;
                    newRegion.tmemEnd = tmemCursor + wordsLeft + tmemAdd;
                    wordsLeft = 0;
                }

                activeRegionsTMEM.push_front(newRegion);

                if (resultRegions != nullptr) {
                    resultRegions->push_back(activeRegionsTMEM.begin());
                }
            }
            };

        insertRegions(false);

        if (RGBA32) {
            insertRegions(true);
        }
    }

    void FramebufferManager::discardRegionsTMEM(uint32_t tmemStart, uint32_t tmemWords, uint32_t tmemMask) {
        tmemStart = tmemStart & tmemMask;

        const uint32_t wordLimit = (tmemMask + 1);
        if ((tmemStart + tmemWords) > wordLimit) {
            const uint32_t leftWords = wordLimit - tmemStart;
            discardRegionsTMEM(tmemStart, leftWords, tmemMask);

            const uint32_t rightWords = tmemWords - leftWords;
            discardRegionsTMEM(0, std::min(tmemStart, rightWords), tmemMask);
        }
        else {
            // An RGBA32 load writes the same words of TMEM's upper half too, where insertRegionsTMEM() tags them for it.
            if (tmemMask == RDP_TMEM_MASK128) {
                discardRegionsTMEM(tmemStart + (RDP_TMEM_WORDS >> 1), tmemWords, RDP_TMEM_MASK64);
            }

            auto it = activeRegionsTMEM.begin();
            const uint32_t tmemEnd = tmemStart + tmemWords;
            while (it != activeRegionsTMEM.end()) {
                if ((it->tmemStart < tmemEnd) && (it->tmemEnd > tmemStart)) {
                    // Region is fully contained within the discard region. Erase the region.
                    if ((it->tmemStart >= tmemStart) && (it->tmemEnd <= tmemEnd)) {
                        it->tmemEnd = it->tmemStart;
                    }
                    // Only the right side of the region is contained withing the discard region. Shrink the region.
                    else if ((it->tmemStart <= tmemStart) && (it->tmemEnd < tmemEnd)) {
                        it->fbTile = {};
                        it->tmemEnd = tmemStart;
                    }
                    // Only the left side of the region is contained withing the discard region. Move the start of the region.
                    else if ((it->tmemStart > tmemStart) && (it->tmemEnd >= tmemEnd)) {
                        it->fbTile = {};
                        it->tmemStart = tmemEnd;
                    }
                    // The discard region is fully contained inside the region but doesn't cover each side. Must shrink the
                    // region to the left side and insert a new one for the right side.
                    else {
                        it->fbTile = {};

                        // Don't add the new region if it'd end up being empty.
                        if (it->tmemEnd != tmemEnd) {
                            RegionTMEM newRegion = *it;
                            newRegion.tmemStart = tmemEnd;
                            activeRegionsTMEM.push_back(newRegion);
                        }

                        it->tmemEnd = tmemStart;
                    }

                    // Region is empty, erase it.
                    if (it->tmemStart == it->tmemEnd) {
                        it = activeRegionsTMEM.erase(it);
                    }
                    else {
                        it++;
                    }
                }
                else {
                    it++;
                }
            }
        }
    }

    void FramebufferManager::synchronizeRegionsTMEM() {
        auto it = activeRegionsTMEM.begin();
        while (it != activeRegionsTMEM.end()) {
            it->syncRequired = false;
            it++;
        }
    }

#if defined(__EMSCRIPTEN__)
    // The tile copy of one framebuffer row of 16 or 32 bits loaded whole at tmemStart, if there is one, as a tile one row
    // high: the row is the same texels whatever line the sampling tile has. A row loaded by a block (LoadBlock) has no
    // line of its own, so checkRegionsTMEM() only finds it for a tile whose line and sampled range match the row's.
    FramebufferManager::CheckCopyResult FramebufferManager::checkRowTileCopy(uint32_t tmemStart, uint8_t siz, uint8_t fmt) const {
        CheckCopyResult result;
        for (const RegionTMEM &region : activeRegionsTMEM) {
            const FramebufferTile &fbTile = region.fbTile;
            if ((region.tmemStart != tmemStart) || !fbTile.valid() || ((fbTile.bottom - fbTile.top) != 1) || (fbTile.siz != siz) || (fbTile.fmt != fmt) || (siz < G_IM_SIZ_16b)) {
                continue;
            }

            const uint32_t tileWidth = fbTile.right - fbTile.left;
            const uint32_t loadedTexels = ((region.tmemEnd - region.tmemStart) << 3) / (1U << siz >> 1);
            if (loadedTexels < tileWidth) {
                continue;
            }

            result.tileId = region.tileCopyId;
            result.tileWidth = tileWidth;
            result.lineWidth = tileWidth;
            result.tileHeight = 1;
            result.fmt = fbTile.fmt;
            result.siz = fbTile.siz;
            break;
        }

        return result;
    }

    // The tile copy of a framebuffer block of 16 or 32 bits loaded at tmemStart with the tile's line, if there is one,
    // whatever the tile's size or mask say past it: checkRegionsTMEM() only finds a copy that holds all the TMEM the tile
    // can sample, and a tile larger than the block loaded (a 32x32 tile over 16x16 texels) can sample more than the copy.
    // Whether the call's texcoords stay inside the copy is checked in fullSync(), as for any tile copy.
    FramebufferManager::CheckCopyResult FramebufferManager::checkLeadingTileCopy(uint32_t tmemStart, uint32_t lineWidth, uint8_t siz, uint8_t fmt) const {
        CheckCopyResult result;
        for (const RegionTMEM &region : activeRegionsTMEM) {
            const FramebufferTile &fbTile = region.fbTile;
            if ((region.tmemStart != tmemStart) || !fbTile.valid() || (fbTile.lineWidth != lineWidth) || (fbTile.siz != siz) || (fbTile.fmt != fmt) || (siz < G_IM_SIZ_16b)) {
                continue;
            }

            result.tileId = region.tileCopyId;
            result.tileWidth = fbTile.right - fbTile.left;
            result.lineWidth = fbTile.lineWidth;
            result.tileHeight = fbTile.bottom - fbTile.top;
            result.fmt = fbTile.fmt;
            result.siz = fbTile.siz;
            break;
        }

        return result;
    }
#endif

    FramebufferManager::CheckCopyResult FramebufferManager::checkRegionsTMEM(uint32_t tmemStart, uint32_t tmemEnd, uint32_t lineWidth, uint8_t siz, uint8_t fmt, uint16_t uls, bool usesTLUT, uint8_t palette) {
        const bool RGBA32 = (siz == G_IM_SIZ_32b) && (fmt == G_IM_FMT_RGBA);
        CheckCopyResult result;
#   if defined(__EMSCRIPTEN__)
        uint32_t syncTMEMStart = tmemEnd;
#   endif
        auto it = activeRegionsTMEM.begin();
        while (it != activeRegionsTMEM.end()) {
            if (!result.syncRequired && it->syncRequired && (tmemStart < it->tmemEnd) && (it->tmemStart < tmemEnd)) {
                result.syncRequired = true;
            }

#       if defined(__EMSCRIPTEN__)
            if (it->syncRequired && (tmemStart < it->tmemEnd) && (it->tmemStart < tmemEnd)) {
                syncTMEMStart = std::min(syncTMEMStart, std::max(it->tmemStart, tmemStart));
            }
#       endif

            if (it->fbTile.valid() && (tmemStart >= it->tmemStart) && (tmemEnd <= it->tmemEnd)) {
                bool validCopy = false;
                bool reinterpret = false;
                uint32_t tileWidth = (it->fbTile.right - it->fbTile.left);
                uint32_t tileLineWidth = it->fbTile.lineWidth;

                // Tile reinterpreation is not required when using RGBA16 and Depth tile copies. Allow
                // the framebuffer manager to perform the conversion instead that preserves the precision.
                if ((it->fbTile.siz == G_IM_SIZ_16b) && (siz == G_IM_SIZ_16b) &&
                    (
                        ((it->fbTile.fmt == G_IM_FMT_RGBA) && (fmt == G_IM_FMT_DEPTH)) ||
                        ((it->fbTile.fmt == G_IM_FMT_DEPTH) && (fmt == G_IM_FMT_RGBA))
                        )
                    )
                {
                    // Do nothing.
                }
                // Tile reinterpretation is always enabled if the source is an 8-bit FB, since special 
                // sampling and decoding are required.
                else if (it->fbTile.siz == G_IM_SIZ_8b) {
                    reinterpret = true;
                }
                // Tile reinterpretation is also required if the formats are different. A strict format
                // difference here is not necessarily true in the case of certain formats that are actually
                // compatible and behave the same way. This logic can be improved in that regard to detect
                // less false positives.
                else if (it->fbTile.fmt != fmt) {
                    reinterpret = true;
                }

                // Detect whether the actual width and pixel size matches, and if it doesn't, if the sizes
                // are compatible.
                if ((tileLineWidth == lineWidth) && (it->fbTile.siz == siz)) {
                    validCopy = true;
                }
                else if ((tileLineWidth < lineWidth) && (it->fbTile.siz > siz)) {
                    uint8_t sizDifference = (it->fbTile.siz - siz);
                    uint32_t sizMultiplier = (1 << sizDifference);
                    if ((tileLineWidth * sizMultiplier) == lineWidth) {
                        tileWidth *= sizMultiplier;
                        tileLineWidth *= sizMultiplier;
                        validCopy = true;
                        reinterpret = true;
                    }
                }
                else if ((tileLineWidth > lineWidth) && (it->fbTile.siz < siz)) {
                    uint8_t sizDifference = (siz - it->fbTile.siz);
                    uint32_t sizMultiplier = (1 << sizDifference);
                    if ((lineWidth * sizMultiplier) == tileLineWidth) {
                        tileWidth /= sizMultiplier;
                        tileLineWidth /= sizMultiplier;
                        validCopy = true;
                        reinterpret = true;
                    }
                }

                // Special condition for RGBA32. Verify if an equivalent region exists in the upper half of TMEM.
                if (validCopy && RGBA32) {
                    const uint32_t TMEMUpper = RDP_TMEM_WORDS >> 1;
                    auto searchIt = activeRegionsTMEM.begin();
                    while (searchIt != activeRegionsTMEM.end()) {
                        if ((searchIt != it) &&
                            (searchIt->tileCopyId == it->tileCopyId) &&
                            (searchIt->tmemStart == (it->tmemStart + TMEMUpper)) &&
                            (searchIt->tmemEnd == (it->tmemEnd + TMEMUpper)))
                        {
                            break;
                        }

                        searchIt++;
                    }

                    if (searchIt == activeRegionsTMEM.end()) {
                        validCopy = false;
                    }
                }

                if (validCopy) {
                    result.tileId = it->tileCopyId;
                    result.tileWidth = tileWidth;
                    result.lineWidth = tileLineWidth;
                    result.tileHeight = it->fbTile.bottom - it->fbTile.top;
                    result.fmt = it->fbTile.fmt;
                    result.siz = it->fbTile.siz;
                    result.reinterpret = reinterpret;
                }

                return result;
            }

            it++;
        }

#   if defined(__EMSCRIPTEN__)
        if (result.syncRequired && !RGBA32) {
            result.syncTMEMStart = syncTMEMStart;
        }
#   endif

        // When using TLUT or RGBA32, the upper region of TMEM must also be checked for possible synchronizations,
        // as it is sampled by the texture. It's not really necessary to check all possible individual
        // pixels sampled by the texture, so we check for the entire upper region of TMEM when it's CI8,
        // and only the pixels indicated by the palette value when it's CI4. If it's RGBA32, we just offset
        // the current region being checked into the upper area of TMEM.
#   if defined(__EMSCRIPTEN__)
        // The TLUT is checked when the range asked for a sync too, since fullSync() can find the call samples none of it.
        if (usesTLUT && (!result.syncRequired || (result.syncTMEMStart > 0))) {
#   else
        if (usesTLUT && !result.syncRequired) {
#   endif
            if (RGBA32) {
                tmemStart += 256;
                tmemEnd += 256;
            }
            else if (siz == G_IM_SIZ_4b) {
                tmemStart = 256 + palette * 16;
                tmemEnd = tmemStart + 16;
            }
            else {
                tmemStart = 256;
                tmemEnd = 512;
            }

            auto it = activeRegionsTMEM.begin();
            while (it != activeRegionsTMEM.end()) {
                if (it->syncRequired && (tmemStart < it->tmemEnd) && (it->tmemStart < tmemEnd)) {
                    result.syncRequired = true;
#               if defined(__EMSCRIPTEN__)
                    result.syncTMEMStart = 0;
#               endif
                    break;
                }

                it++;
            }
        }

        return result;
    }

    void FramebufferManager::clearUsedTileCopies() {
        scratchChangePool.reset();
        reinterpretTileCache.clear();
        usedTimestamp++;
    }

    uint64_t FramebufferManager::getUsedTimestamp() const {
        return usedTimestamp;
    }

    bool FramebufferManager::regionsTMEMUseTileCopy(uint64_t tileCopyId) const {
        // A copy still in TMEM can be drawn with by a later display list, which reaches it by its ID.
        for (const RegionTMEM &region : activeRegionsTMEM) {
            if (region.tileCopyId == tileCopyId) {
                return true;
            }
        }

        return false;
    }

    // What the tile copy tileCopyId found for a tile at TMEM address tmem holds, the same from frame to frame where its
    // ID, reused for whichever copy of its size is made next, isn't: the framebuffer's address, the rect of it copied,
    // its format and line, and where the tile's TMEM is in the region the copy was loaded to. Looked up after the check
    // that found the copy (checkRegionsTMEM() and the rest), from the same regions, by the tile's own address: the
    // region with the copy's ID that holds it, or holds it masked to TMEM's lower half (as an RGBA32 or TLUT tile is
    // checked), or else, for a tile whose range wrapped around TMEM and was checked whole, the first with the copy's ID.
    // 0 when no region has the ID.
    uint64_t FramebufferManager::tileCopySource(uint64_t tileCopyId, uint32_t tmem) const {
        const RegionTMEM *found = nullptr;
        uint32_t offset = 0;
        for (const RegionTMEM &region : activeRegionsTMEM) {
            if (region.tileCopyId != tileCopyId) {
                continue;
            }

            const uint32_t lowerTMEM = tmem & RDP_TMEM_MASK128;
            if ((tmem >= region.tmemStart) && (tmem < region.tmemEnd)) {
                found = &region;
                offset = tmem - region.tmemStart;
                break;
            }
            else if ((lowerTMEM >= region.tmemStart) && (lowerTMEM < region.tmemEnd)) {
                found = &region;
                offset = lowerTMEM - region.tmemStart;
                break;
            }
            else if (found == nullptr) {
                found = &region;
            }
        }

        if (found == nullptr) {
            return 0;
        }

        const FramebufferTile &fbTile = found->fbTile;
        const uint32_t key[] = { fbTile.address, fbTile.left, fbTile.top, fbTile.right, fbTile.bottom, fbTile.lineWidth,
            (uint32_t(fbTile.siz) << 8) | fbTile.fmt, offset };
        return XXH3_64bits(key, sizeof(key));
    }

    uint64_t FramebufferManager::findTileCopyId(uint32_t width, uint32_t height) {
        assert(width > 0);
        assert(height > 0);

        uint32_t textureWidth = width;
        uint32_t textureHeight = height;
        fixSizeToMultiple(textureWidth, textureHeight);

        for (auto &it : tileCopies) {
            TileCopy &tileCopy = it.second;
            if (tileCopy.usedTimestamp == usedTimestamp) {
                continue;
            }

            // Only reuse exact matches.
            if ((tileCopy.textureWidth == textureWidth) && (tileCopy.textureHeight == textureHeight) && !regionsTMEMUseTileCopy(it.first)) {
                tileCopy.usedWidth = width;
                tileCopy.usedHeight = height;
                tileCopy.usedTimestamp = usedTimestamp;
                return it.first;
            }
        }

        // Make a new tile with an Id no earlier tile had, so one named by a workload made before destroyAllTileCopies isn't
        // taken for it.
        const uint64_t newId = ++tileCopyIdCounter;
        TileCopy &tileCopy = tileCopies[newId];
        tileCopy.id = newId;
        tileCopy.textureWidth = textureWidth;
        tileCopy.textureHeight = textureHeight;
        tileCopy.usedWidth = width;
        tileCopy.usedHeight = height;
        tileCopy.usedTimestamp = usedTimestamp;

        return newId;
    }

    void FramebufferManager::storeRAM(FramebufferStorage &fbStorage, const uint8_t *RDRAM, uint32_t fbPairIndex) {
        assert(RDRAM != nullptr);

        auto it = framebuffers.begin();
        while (it != framebuffers.end()) {
            const uint8_t *fbRAM = &RDRAM[it->first];
            fbStorage.store(fbPairIndex, it->first, fbRAM, it->second.RAMBytes);
            it++;
        }
    }

    void FramebufferManager::checkRAM(const uint8_t *RDRAM, std::vector<Framebuffer *> &differentFbs, bool updateHashes) {
        assert(RDRAM != nullptr);

        differentFbs.clear();
        auto it = framebuffers.begin();
        while (it != framebuffers.end()) {
            const uint8_t *fbRAM = &RDRAM[it->first];
            uint64_t currentHash = XXH3_64bits(fbRAM, it->second.RAMBytes);
            if (currentHash != it->second.RAMHash) {
                differentFbs.push_back(&it->second);

                if (updateHashes) {
                    it->second.RAMHash = currentHash;
                    it->second.RAMHashCopied = false;
                }
            }

            it++;
        }
    }

    void FramebufferManager::uploadRAM(RenderWorker *renderWorker, Framebuffer **differentFbs, size_t differentFbsCount, FramebufferChangePool &fbChangePool,
        const uint8_t *RDRAM, bool canDiscard, std::vector<FramebufferOperation> &fbOps, std::vector<uint32_t> &fbDiscards, const ShaderLibrary *shaderLibrary)
    {
        assert(renderWorker != nullptr);
        assert(RDRAM != nullptr);

        fbOps.clear();

        size_t fbIndex = 0;
        for (size_t i = 0; i < differentFbsCount; i++) {
            Framebuffer *fb = differentFbs[i];
            const uint8_t *fbRAM = &RDRAM[fb->addressStart];
            const FramebufferChange::Type fbChangeType = (fb->lastWriteFmt == G_IM_FMT_DEPTH) ? FramebufferChange::Type::Depth : FramebufferChange::Type::Color;
            FramebufferChange &fbChange = fbChangePool.use(renderWorker, fbChangeType, fb->width, fb->height, shaderLibrary->usesHDR);
            // Each upload takes the next read buffer of the framebuffer's history, which only a workload that draws into
            // the framebuffer starts over. One the CPU writes and no workload draws into took a new one at every check of
            // RAM it changed in, a buffer and an upload buffer of its size each, and on the web the copy of its bytes the
            // change count compares with: Dinosaur Planet's desktop build grew its video memory about 20 MB a second, and
            // its page its heap 9 MB and Chrome's GPU process 25-30 MB a second until it ran out. Only the newest read
            // buffer is compared with, so the history starts over here too, unless a render to RAM is still to be read back
            // from one of its buffers.
            if (fb->nativeTarget.writeBufferHistoryIndex >= fb->nativeTarget.writeBufferHistoryCount) {
                fb->nativeTarget.resetBufferHistory();
            }
            const uint32_t DifferenceFractionNum = 1;
            const uint32_t DifferenceFractionDiv = 4;
            const uint32_t differentPixels = fb->copyRAMToNativeAndChanges(renderWorker, fbChange, fbRAM, 0, fb->height, fb->lastWriteFmt, false, shaderLibrary);
            const uint32_t differentBytes = differentPixels << fb->siz >> 1;
            fb->modifiedBytes += differentBytes;

            const uint32_t differentBytesLimit = (fb->RAMBytes * DifferenceFractionNum) / DifferenceFractionDiv;
            const bool discardFb = canDiscard && (fb->modifiedBytes >= differentBytesLimit);
            if (discardFb) {
                fbDiscards.emplace_back(fb->addressStart);
            }
            else {
                FramebufferOperation changesOp;
                changesOp.type = FramebufferOperation::Type::WriteChanges;
                changesOp.writeChanges.address = fb->addressStart;
                changesOp.writeChanges.id = fbChange.id;
                fbOps.emplace_back(changesOp);
            }

            fbIndex++;
        }
    }

    void FramebufferManager::resetTracking() {
        auto it = framebuffers.begin();
        while (it != framebuffers.end()) {
            it->second.maxHeight = 0;
            it->second.ditherPatterns.fill(0);
            it++;
        }
    }

    void FramebufferManager::hashTracking(const uint8_t *RDRAM) {
        auto it = framebuffers.begin();
        while (it != framebuffers.end()) {
            if ((it->second.maxHeight > 0) && (it->second.RAMBytes > 0)) {
                it->second.RAMHash = XXH3_64bits(&RDRAM[it->first], it->second.RAMBytes);
                it->second.RAMHashCopied = true;
            }

            it++;
        }
    }

    void FramebufferManager::keepDrawnRAM(const uint8_t *RDRAM, uint32_t address) {
        Framebuffer *fb = find(address);
        if ((fb != nullptr) && (fb->maxHeight > 0) && (fb->RAMBytes > 0)) {
            fb->drawnRAM.assign(&RDRAM[fb->addressStart], &RDRAM[fb->addressStart] + fb->RAMBytes);
        }
    }

    void FramebufferManager::forgetDrawnRAM() {
        for (auto &it : framebuffers) {
            if (!it.second.drawnRAM.empty()) {
                it.second.drawnRAM = std::vector<uint8_t>();
                it.second.cpuChangedBytes = 0;
            }
        }
    }

    bool FramebufferManager::checkCPUWrites(const uint8_t *RDRAM, std::vector<uint32_t> &fbDiscards) {
        // The same fraction of a framebuffer's bytes uploadRAM() drops it at.
        const uint32_t DifferenceFractionNum = 1;
        const uint32_t DifferenceFractionDiv = 4;
        bool discarded = false;
        for (auto &it : framebuffers) {
            Framebuffer &fb = it.second;
            const size_t byteCount = fb.drawnRAM.size();
            if (byteCount == 0) {
                continue;
            }

            const uint8_t *fbRAM = &RDRAM[fb.addressStart];
            uint8_t *drawnRAM = fb.drawnRAM.data();
            if (std::equal(fbRAM, fbRAM + byteCount, drawnRAM)) {
                continue;
            }

            uint32_t differentBytes = 0;
            for (size_t i = 0; i < byteCount; i++) {
                differentBytes += (fbRAM[i] != drawnRAM[i]) ? 1 : 0;
            }

            fb.cpuChangedBytes += differentBytes;
            if (fb.cpuChangedBytes >= ((fb.RAMBytes * DifferenceFractionNum) / DifferenceFractionDiv)) {
                fbDiscards.emplace_back(fb.addressStart);
                discarded = true;
            }
            else {
                std::copy(fbRAM, fbRAM + byteCount, drawnRAM);
            }
        }

        return discarded;
    }

    void FramebufferManager::changeRAM(Framebuffer *changedFb, uint32_t addressStart, uint32_t addressEnd) {
        assert(changedFb != nullptr);

        auto it = framebuffers.begin();
        while (it != framebuffers.end()) {
            if ((&it->second != changedFb) && (it->second.overlaps(addressStart, addressEnd))) {
                it->second.rdramChanged = true;
            }

            it++;
        }
    }

    void FramebufferManager::resetOperations() {
        descriptorReinterpretSetsCount = 0;
    }

    void FramebufferManager::setupOperations(RenderWorker *renderWorker, const std::vector<FramebufferOperation> &operations, hlslpp::float2 resolutionScale, RenderTargetManager &targetManager, std::unordered_set<RenderTarget *> *resizedTargets) {
        assert(renderWorker != nullptr);

        for (const FramebufferOperation &op : operations) {
            switch (op.type) {
            case FramebufferOperation::Type::WriteChanges: {
                // No setup required.
                break;
            }
            case FramebufferOperation::Type::CreateTileCopy: {
                createTileCopySetup(renderWorker, op, resolutionScale, targetManager, resizedTargets);
                break;
            }
            case FramebufferOperation::Type::ReinterpretTile: {
                reinterpretTileSetup(renderWorker, op, resolutionScale, targetManager.usesHDR);
                break;
            }
            default:
                assert(false && "Unknown operation type");
                break;
            }
        }
    }

    void FramebufferManager::recordOperations(RenderWorker *renderWorker, const FramebufferChangePool *fbChangePool, const FramebufferStorage *fbStorage, const ShaderLibrary *shaderLibrary, TextureCache *textureCache,
        const std::vector<FramebufferOperation> &operations, RenderTargetManager &targetManager, hlslpp::float2 resolutionScale, uint32_t maxFbPairIndex, uint64_t submissionFrame)
    {
        assert(renderWorker != nullptr);

        thread_local CommandListCopies cmdListCopies;
        thread_local CommandListReinterpretations cmdListReinterpretations;
        thread_local CommandListDiscards cmdListDiscards;
        cmdListCopies.clear();
        cmdListReinterpretations.clear();
        cmdListDiscards.clear();

        // The tile copies whose bytes an operation splits into IA8's two halves. Averaging the samples of two such bytes doesn't average
        // their halves: between 0x00 and 0x74, whose alpha is 4, halfway is 0x3A, whose alpha is 10.
        for (const FramebufferOperation &op : operations) {
            if ((op.type == FramebufferOperation::Type::ReinterpretTile) && (op.reinterpretTile.srcSiz == G_IM_SIZ_8b) &&
                (op.reinterpretTile.dstSiz == G_IM_SIZ_8b) && (op.reinterpretTile.dstFmt == G_IM_FMT_IA))
            {
                cmdListCopies.tilesReadAsIA8.insert(op.reinterpretTile.srcId);
            }
        }

        for (const FramebufferOperation &op : operations) {
            switch (op.type) {
            case FramebufferOperation::Type::WriteChanges: {
                assert(fbChangePool != nullptr);
                writeChanges(renderWorker, *fbChangePool, op, targetManager, shaderLibrary);
                break;
            }
            case FramebufferOperation::Type::CreateTileCopy: {
                assert(fbStorage != nullptr);
                createTileCopyRecord(renderWorker, op, *fbStorage, targetManager, resolutionScale, maxFbPairIndex, cmdListCopies, cmdListDiscards, shaderLibrary);
                break;
            }
            case FramebufferOperation::Type::ReinterpretTile: {
                assert(textureCache != nullptr);
                reinterpretTileRecord(renderWorker, op, *textureCache, resolutionScale, submissionFrame, shaderLibrary->usesHDR, cmdListReinterpretations, cmdListDiscards);
                break;
            }
            default:
                assert(false && "Unknown operation type");
                break;
            }
        }

        thread_local std::vector<RenderTextureBarrier> beforeDiscardBarriers;
        const bool discardTextures = !cmdListDiscards.cmdListDiscards.empty();
        if (discardTextures) {
            beforeDiscardBarriers.clear();

            for (RenderTexture *texture : cmdListDiscards.cmdListDiscards) {
                beforeDiscardBarriers.emplace_back(RenderTextureBarrier(texture, RenderTextureLayout::COLOR_WRITE));
            }

            renderWorker->commandList->barriers(RenderBarrierStage::GRAPHICS, beforeDiscardBarriers);

            for (RenderTexture *texture : cmdListDiscards.cmdListDiscards) {
                renderWorker->commandList->discardTexture(texture);
            }
        }

        thread_local std::vector<RenderTextureBarrier> tileCopyBeforeBarriers;
        thread_local std::vector<RenderTextureBarrier> tileCopyAfterBarriers;
        const bool copyRegions = !cmdListCopies.cmdListCopyRegions.empty();
        if (copyRegions) {
            tileCopyBeforeBarriers.clear();
            tileCopyAfterBarriers.clear();

#       if defined(__EMSCRIPTEN__)
            // On the web each region is a texture copy instead of a draw. A draw into a tile copy's own framebuffer is
            // a render pass of its own in WebGPU, and a browser spends far more of its CPU on a pass than on a copy: a
            // game that reads its framebuffer back line by line made ~200 passes a present this way. WebGPU orders its
            // copies itself, so the drivers' synchronization quirks the draws avoid (below) don't arise. The source
            // and the tile copy are both colorBufferFormat and the draw loads each texel 1:1, so a copy writes the same.
            const RenderTextureLayout dstLayout = RenderTextureLayout::COPY_DEST;
            const RenderTextureLayout srcLayout = RenderTextureLayout::COPY_SOURCE;
            const RenderBarrierStages copyStage = RenderBarrierStage::COPY;
#       else
            const RenderTextureLayout dstLayout = RenderTextureLayout::COLOR_WRITE;
            const RenderTextureLayout srcLayout = RenderTextureLayout::SHADER_READ;
            const RenderBarrierStages copyStage = RenderBarrierStage::GRAPHICS;
#       endif
            for (const CommandListCopyRegion &copy : cmdListCopies.cmdListCopyRegions) {
                tileCopyBeforeBarriers.push_back(RenderTextureBarrier(copy.dstTexture, dstLayout));
                tileCopyAfterBarriers.push_back(RenderTextureBarrier(copy.dstTexture, RenderTextureLayout::SHADER_READ));
            }

            for (RenderTarget *renderTarget : cmdListCopies.copyRegionTargets) {
                tileCopyBeforeBarriers.emplace_back(RenderTextureBarrier(renderTarget->getResolvedTexture(), srcLayout));
            }

            renderWorker->commandList->barriers(copyStage, tileCopyBeforeBarriers);

#       if defined(__EMSCRIPTEN__)
            for (const CommandListCopyRegion &copy : cmdListCopies.cmdListCopyRegions) {
                // A tile that starts past the target's edge has nothing to copy: its size wrapped below zero.
                const float width = copy.pushConstants.uvScale.x;
                const float height = copy.pushConstants.uvScale.y;
                if ((width < 1.0f) || (height < 1.0f) || (width > float(RenderTarget::MaxDimension)) || (height > float(RenderTarget::MaxDimension))) {
                    continue;
                }

                const int32_t left = int32_t(copy.pushConstants.uvScroll.x);
                const int32_t top = int32_t(copy.pushConstants.uvScroll.y);
                const RenderBox srcBox(left, top, left + int32_t(std::lround(width)), top + int32_t(std::lround(height)));
                renderWorker->commandList->copyTextureRegion(RenderTextureCopyLocation::Subresource(copy.dstTexture), RenderTextureCopyLocation::Subresource(copy.srcTexture), 0, 0, 0, &srcBox);
            }
#       else

            // Use the rasterization pipeline to copy the texture regions. Using the dedicated transfer commands does not behave consistently
            // enough across hardware to use it directly when it comes to synchronization due to unknown reasons found during testing (probably
            // due to transfer granularity or synchronization exceptions on legacy barriers when it comes to copy operations).
            const ShaderRecord &textureCopy = shaderLibrary->textureCopy;
            renderWorker->commandList->setPipeline(textureCopy.pipeline.get());
            renderWorker->commandList->setGraphicsPipelineLayout(textureCopy.pipelineLayout.get());
            renderWorker->commandList->setVertexBuffers(0, nullptr, 0, nullptr);

            RenderDescriptorSet *lastDescriptorSet = nullptr;
            for (const CommandListCopyRegion &copy : cmdListCopies.cmdListCopyRegions) {
                renderWorker->commandList->setFramebuffer(copy.dstFramebuffer);
                renderWorker->commandList->setViewports(RenderViewport(0.0f, 0.0f, copy.pushConstants.uvScale.x, copy.pushConstants.uvScale.y));
                renderWorker->commandList->setScissors(RenderRect(0, 0, std::lround(copy.pushConstants.uvScale.x), std::lround(copy.pushConstants.uvScale.y)));
                if (copy.descriptorSet != lastDescriptorSet) {
                    renderWorker->commandList->setGraphicsDescriptorSet(copy.descriptorSet, 0);
                    lastDescriptorSet = copy.descriptorSet;
                }

                renderWorker->commandList->setGraphicsPushConstants(0, &copy.pushConstants);
                renderWorker->commandList->drawInstanced(3, 1, 0, 0);
            }
#       endif

            renderWorker->commandList->barriers(RenderBarrierStage::GRAPHICS_AND_COMPUTE, tileCopyAfterBarriers);
        }

        // The tiles that take their target's first sample. A draw on the web too: WebGPU can't copy a multisampled texture into one that isn't.
        if (!cmdListCopies.sampleRegions.empty()) {
            tileCopyBeforeBarriers.clear();
            tileCopyAfterBarriers.clear();

            for (const CommandListCopyRegion &region : cmdListCopies.sampleRegions) {
                tileCopyBeforeBarriers.push_back(RenderTextureBarrier(region.dstTexture, RenderTextureLayout::COLOR_WRITE));
                tileCopyAfterBarriers.push_back(RenderTextureBarrier(region.dstTexture, RenderTextureLayout::SHADER_READ));
            }

            for (RenderTarget *renderTarget : cmdListCopies.sampleRegionTargets) {
                tileCopyBeforeBarriers.push_back(RenderTextureBarrier(renderTarget->texture.get(), RenderTextureLayout::SHADER_READ));
            }

            renderWorker->commandList->barriers(RenderBarrierStage::GRAPHICS, tileCopyBeforeBarriers);

            const ShaderRecord &textureSample = shaderLibrary->textureSample;
            renderWorker->commandList->setPipeline(textureSample.pipeline.get());
            renderWorker->commandList->setGraphicsPipelineLayout(textureSample.pipelineLayout.get());
            renderWorker->commandList->setVertexBuffers(0, nullptr, 0, nullptr);
            for (const CommandListCopyRegion &region : cmdListCopies.sampleRegions) {
                const interop::float2 &size = region.pushConstants.uvScale;
                renderWorker->commandList->setFramebuffer(region.dstFramebuffer);
                renderWorker->commandList->setViewports(RenderViewport(0.0f, 0.0f, size.x, size.y));
                renderWorker->commandList->setScissors(RenderRect(0, 0, std::lround(size.x), std::lround(size.y)));
                renderWorker->commandList->setGraphicsDescriptorSet(region.descriptorSet, 0);
                renderWorker->commandList->setGraphicsPushConstants(0, &region.pushConstants);
                renderWorker->commandList->drawInstanced(3, 1, 0, 0);
            }

            renderWorker->commandList->barriers(RenderBarrierStage::GRAPHICS_AND_COMPUTE, tileCopyAfterBarriers);
        }

        const bool reinterpretTiles = !cmdListReinterpretations.cmdListDispatches.empty();
        if (reinterpretTiles) {
            tileCopyBeforeBarriers.clear();
            tileCopyAfterBarriers.clear();

            for (const CommandListReinterpretDispatch &dispatch : cmdListReinterpretations.cmdListDispatches) {
                tileCopyBeforeBarriers.push_back(RenderTextureBarrier(dispatch.dstTexture, RenderTextureLayout::GENERAL));
                tileCopyAfterBarriers.push_back(RenderTextureBarrier(dispatch.dstTexture, RenderTextureLayout::SHADER_READ));
            }

            renderWorker->commandList->barriers(RenderBarrierStage::COMPUTE, tileCopyBeforeBarriers);

            const ShaderRecord &shaderRecord = shaderLibrary->fbReinterpret;
            renderWorker->commandList->setPipeline(shaderRecord.pipeline.get());
            renderWorker->commandList->setComputePipelineLayout(shaderRecord.pipelineLayout.get());
            for (const CommandListReinterpretDispatch &dispatch : cmdListReinterpretations.cmdListDispatches) {
                const interop::uint2 &res = dispatch.reinterpretCB.resolution;
                const uint32_t dispatchX = (res.x + FB_COMMON_WORKGROUP_SIZE - 1) / FB_COMMON_WORKGROUP_SIZE;
                const uint32_t dispatchY = (res.y + FB_COMMON_WORKGROUP_SIZE - 1) / FB_COMMON_WORKGROUP_SIZE;
                renderWorker->commandList->setComputeDescriptorSet(dispatch.descriptorSet, 0);
                renderWorker->commandList->setComputePushConstants(0, &dispatch.reinterpretCB);
                renderWorker->commandList->dispatch(dispatchX, dispatchY, 1);
            }

            renderWorker->commandList->barriers(RenderBarrierStage::GRAPHICS_AND_COMPUTE, tileCopyAfterBarriers);
        }
    }

    void FramebufferManager::performOperations(RenderWorker *renderWorker, const FramebufferChangePool *fbChangePool, const FramebufferStorage *fbStorage, const ShaderLibrary *shaderLibrary,
        TextureCache *textureCache, const std::vector<FramebufferOperation> &operations, RenderTargetManager &targetManager, hlslpp::float2 resolutionScale, uint32_t maxFbPairIndex,
        uint64_t submissionFrame, std::unordered_set<RenderTarget *> *resizedTargets)
    {
        resetOperations();
        setupOperations(renderWorker, operations, resolutionScale, targetManager, resizedTargets);
        recordOperations(renderWorker, fbChangePool, fbStorage, shaderLibrary, textureCache, operations, targetManager, resolutionScale, maxFbPairIndex, submissionFrame);
    }

    void FramebufferManager::performDiscards(const std::vector<uint32_t> &discards) {
        for (uint32_t address : discards) {
            auto it = framebuffers.find(address);
            if (it != framebuffers.end()) {
                framebuffers.erase(it);
            }
        }
    }

    void FramebufferManager::destroyAllTileCopies() {
        tileCopies.clear();
    }

    uint64_t FramebufferManager::nextWriteTimestamp() {
        return ++writeTimestamp;
    }
};