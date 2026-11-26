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

#include "config.h"
#include "RFBPixelConverter.h"

#include <wtf/StdLibExtras.h>

namespace WebKit {

bool RFBPixelFormat::isNative() const
{
    return bitsPerPixel == 32 && !bigEndian && trueColor
        && redMax == 255 && greenMax == 255 && blueMax == 255
        && redShift == 16 && greenShift == 8 && !blueShift;
}

static unsigned bitWidth(uint16_t value)
{
    unsigned width = 0;
    for (; value; value >>= 1)
        ++width;
    return width;
}

bool RFBPixelFormat::isValid() const
{
    if (bitsPerPixel != 8 && bitsPerPixel != 16 && bitsPerPixel != 32)
        return false;
    if (!trueColor)
        return false;
    auto fits = [&](uint16_t max, uint8_t shift) {
        return max && shift + bitWidth(max) <= bitsPerPixel;
    };
    return fits(redMax, redShift) && fits(greenMax, greenShift) && fits(blueMax, blueShift);
}

bool RFBPixelFormat::supportsCompactPixels() const
{
    // Tight TPIXEL: 32 bpp, depth 24, 8 bits per channel within the low 24 bits.
    return bitsPerPixel == 32 && depth == 24 && redMax == 255 && greenMax == 255 && blueMax == 255
        && redShift <= 16 && greenShift <= 16 && blueShift <= 16;
}

RFBPixelFormat::CompactPixelBytes RFBPixelFormat::zrleCompactPixelBytes() const
{
    // RFC 6143, 7.7.6: true color, 32 bpp, depth <= 24, and all color bits in
    // either the 3 least or the 3 most significant bytes.
    if (!trueColor || bitsPerPixel != 32 || depth > 24)
        return CompactPixelBytes::None;
    uint64_t mask = (static_cast<uint64_t>(redMax) << redShift) | (static_cast<uint64_t>(greenMax) << greenShift) | (static_cast<uint64_t>(blueMax) << blueShift);
    if (!(mask & ~0xffffffULL))
        return CompactPixelBytes::Low;
    if (!(mask & 0xff) && !(mask & ~0xffffffffULL))
        return CompactPixelBytes::High;
    return CompactPixelBytes::None;
}

RFBPixelConverter::RFBPixelConverter(const RFBPixelFormat& format)
    : m_format(format)
    , m_cpixelBytes(format.zrleCompactPixelBytes())
{
    for (unsigned value = 0; value < 256; ++value) {
        m_redTable[value] = ((value * format.redMax + 127) / 255) << format.redShift;
        m_greenTable[value] = ((value * format.greenMax + 127) / 255) << format.greenShift;
        m_blueTable[value] = ((value * format.blueMax + 127) / 255) << format.blueShift;
    }
}

void RFBPixelConverter::writePixel(uint32_t pixel, uint8_t* destination, bool compact) const
{
    WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
    if (compact && m_format.supportsCompactPixels()) {
        // Tight TPIXELs are always red, green, blue (8 bits each), whatever the
        // byte order and shifts of the pixel format (unlike ZRLE CPIXELs).
        destination[0] = pixel >> m_format.redShift;
        destination[1] = pixel >> m_format.greenShift;
        destination[2] = pixel >> m_format.blueShift;
        return;
    }

    switch (bytesPerPixel()) {
    case 4:
        if (m_format.bigEndian) {
            destination[0] = pixel >> 24;
            destination[1] = pixel >> 16;
            destination[2] = pixel >> 8;
            destination[3] = pixel;
        } else {
            destination[0] = pixel;
            destination[1] = pixel >> 8;
            destination[2] = pixel >> 16;
            destination[3] = pixel >> 24;
        }
        break;
    case 2:
        if (m_format.bigEndian) {
            destination[0] = pixel >> 8;
            destination[1] = pixel;
        } else {
            destination[0] = pixel;
            destination[1] = pixel >> 8;
        }
        break;
    case 1:
        destination[0] = pixel;
        break;
    }
    WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
}

void RFBPixelConverter::writeCPixel(uint32_t pixel, uint8_t* destination) const
{
    WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
    switch (m_cpixelBytes) {
    case RFBPixelFormat::CompactPixelBytes::Low:
        if (m_format.bigEndian) {
            destination[0] = pixel >> 16;
            destination[1] = pixel >> 8;
            destination[2] = pixel;
        } else {
            destination[0] = pixel;
            destination[1] = pixel >> 8;
            destination[2] = pixel >> 16;
        }
        return;
    case RFBPixelFormat::CompactPixelBytes::High:
        if (m_format.bigEndian) {
            destination[0] = pixel >> 24;
            destination[1] = pixel >> 16;
            destination[2] = pixel >> 8;
        } else {
            destination[0] = pixel >> 8;
            destination[1] = pixel >> 16;
            destination[2] = pixel >> 24;
        }
        return;
    case RFBPixelFormat::CompactPixelBytes::None:
        writePixel(pixel, destination, false);
        return;
    }
    WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
}

void RFBPixelConverter::convertRow(std::span<uint8_t> destination, std::span<const uint8_t> source, unsigned width, bool compact) const
{
    if (!compact && m_format.isNative()) {
        memcpySpan(destination.first(static_cast<size_t>(width) * 4), source.first(static_cast<size_t>(width) * 4));
        return;
    }

    unsigned step = compact ? compactBytesPerPixel() : bytesPerPixel();
    RELEASE_ASSERT(destination.size() >= static_cast<size_t>(width) * step && source.size() >= static_cast<size_t>(width) * 4);
    WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN
    const uint8_t* src = source.data();
    uint8_t* dst = destination.data();
    for (unsigned x = 0; x < width; ++x, src += 4, dst += step)
        writePixel(pixelFromBGRA(src), dst, compact);
    WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
}

} // namespace WebKit
