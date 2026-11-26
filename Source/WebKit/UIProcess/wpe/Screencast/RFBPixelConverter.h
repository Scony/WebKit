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

#include <array>
#include <span>
#include <wtf/Forward.h>

namespace WebKit {

// RFB PIXEL_FORMAT (RFC 6143, 7.4).
struct RFBPixelFormat {
    uint8_t bitsPerPixel { 32 };
    uint8_t depth { 24 };
    bool bigEndian { false };
    bool trueColor { true };
    uint16_t redMax { 255 };
    uint16_t greenMax { 255 };
    uint16_t blueMax { 255 };
    uint8_t redShift { 16 };
    uint8_t greenShift { 8 };
    uint8_t blueShift { 0 };

    // The server's own format: BGRA in memory, i.e. what the shadow framebuffer holds.
    bool isNative() const;
    // Whether this is a true color format whose channels fit into bitsPerPixel.
    bool isValid() const;
    // Whether Tight may send 3-byte "TPIXEL"s instead of full pixels.
    bool supportsCompactPixels() const;

    // Which 3 bytes of a 32-bit pixel ZRLE may send as "CPIXEL"s, if any.
    enum class CompactPixelBytes : uint8_t { None, Low, High };
    CompactPixelBytes zrleCompactPixelBytes() const;
};

// Converts BGRA pixels (the shadow framebuffer format) into a client pixel format.
class RFBPixelConverter {
public:
    explicit RFBPixelConverter(const RFBPixelFormat& = { });

    const RFBPixelFormat& format() const { return m_format; }
    unsigned bytesPerPixel() const { return m_format.bitsPerPixel / 8; }
    unsigned compactBytesPerPixel() const { return m_format.supportsCompactPixels() ? 3 : bytesPerPixel(); }

    uint32_t pixel(uint8_t red, uint8_t green, uint8_t blue) const { return m_redTable[red] | m_greenTable[green] | m_blueTable[blue]; }
    // Pixel value of a BGRA source pixel.
    uint32_t pixelFromBGRA(const uint8_t* bgra) const
    {
        WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
        return pixel(bgra[2], bgra[1], bgra[0]);
        WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
    }

    // Writes |pixel| in the client byte order; |compact| writes a Tight TPIXEL (R, G, B).
    void writePixel(uint32_t pixel, uint8_t* destination, bool compact) const;

    // ZRLE CPIXELs.
    unsigned cpixelSize() const { return m_cpixelBytes != RFBPixelFormat::CompactPixelBytes::None ? 3 : bytesPerPixel(); }
    void writeCPixel(uint32_t pixel, uint8_t* destination) const;

    // Converts |width| BGRA pixels; |destination| must hold width * (compact ? compactBytesPerPixel() : bytesPerPixel()) bytes.
    void convertRow(std::span<uint8_t> destination, std::span<const uint8_t> source, unsigned width, bool compact = false) const;

private:
    RFBPixelFormat m_format;
    RFBPixelFormat::CompactPixelBytes m_cpixelBytes { RFBPixelFormat::CompactPixelBytes::None };
    std::array<uint32_t, 256> m_redTable;
    std::array<uint32_t, 256> m_greenTable;
    std::array<uint32_t, 256> m_blueTable;
};

} // namespace WebKit
