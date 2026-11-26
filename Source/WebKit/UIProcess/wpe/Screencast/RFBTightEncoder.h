/*
 * Copyright (C) 2026 Igalia S.L.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#include "RFBPixelConverter.h"
#include "ScreencastController.h"
#include <array>
#include <optional>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

namespace WebKit {

// Tight encoding (RFB encoding 7) as implemented by TightVNC/TigerVNC/noVNC:
// solid fills, palette (1 or 8 bits per pixel) and full color data compressed
// with zlib, and JPEG when the client asked for a quality level. Every
// rectangle resets its zlib stream, so rectangles are encoded in parallel.
// One encoder per client connection.
class RFBTightEncoder {
    WTF_MAKE_TZONE_ALLOCATED(RFBTightEncoder);
public:
    RFBTightEncoder();
    ~RFBTightEncoder();

    // RFB compression level pseudo-encoding (0-9).
    void setCompressionLevel(unsigned);
    // RFB JPEG quality level pseudo-encoding (0-9); nullopt disables JPEG.
    void setQualityLevel(std::optional<unsigned>);

    // Appends Tight rectangles (headers included) covering |rects|, which must be
    // inside the framebuffer. Returns the number of rectangles appended.
    // Sub-rectangles are encoded in parallel.
    unsigned encode(Vector<uint8_t>& output, const ScreencastController::Framebuffer&, std::span<const WebCore::IntRect>, const RFBPixelConverter&);

    struct Stats {
        unsigned fills { 0 };
        unsigned palettes { 0 };
        unsigned fullColors { 0 };
        unsigned jpegs { 0 };
    };
    Stats takeStats();

private:
    enum class Stream : uint8_t { FullColor = 0, Mono = 1, Indexed = 2 };

    // These run concurrently on worker threads: they must only read encoder state.
    enum class Kind : uint8_t { Fill, Palette, FullColor, Jpeg };
    Kind encodeSubrectangle(Vector<uint8_t>& output, const ScreencastController::Framebuffer&, const WebCore::IntRect&, const RFBPixelConverter&) const;
    void appendFill(Vector<uint8_t>& output, uint32_t bgr, const RFBPixelConverter&) const;
    void appendPalette(Vector<uint8_t>& output, const ScreencastController::Framebuffer&, const WebCore::IntRect&, std::span<const uint32_t> palette, const RFBPixelConverter&) const;
    void appendFullColor(Vector<uint8_t>& output, const ScreencastController::Framebuffer&, const WebCore::IntRect&, const RFBPixelConverter&) const;
    bool appendJPEG(Vector<uint8_t>& output, const ScreencastController::Framebuffer&, const WebCore::IntRect&) const;
    void appendCompressedData(Vector<uint8_t>& output, size_t controlOffset, Stream, std::span<const uint8_t>) const;

    unsigned m_compressionLevel { 1 };
    std::optional<unsigned> m_qualityLevel;
    Stats m_stats;
};

} // namespace WebKit
