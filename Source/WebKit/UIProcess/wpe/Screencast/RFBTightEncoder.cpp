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
#include "RFBTightEncoder.h"

#include "ScreencastParallel.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkPixmap.h>
#include <skia/core/SkStream.h>
#include <skia/encode/SkJpegEncoder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END

#include <wtf/StdLibExtras.h>
#include <wtf/TZoneMallocInlines.h>
#include <zlib.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RFBTightEncoder);

namespace Tight {

static constexpr int32_t encoding = 7;
static constexpr uint8_t fillControl = 0x80;
static constexpr uint8_t jpegControl = 0x90;
static constexpr uint8_t explicitFilter = 0x40;
static constexpr uint8_t paletteFilter = 1;
// Limits from the Tight specification / reference implementations.
static constexpr int maxRectangleWidth = 2048;
static constexpr int maxRectanglePixels = 65536;
static constexpr size_t minCompressedDataSize = 12;
static constexpr unsigned maxPaletteColors = 16;
// JPEG quality per RFB quality level (as libvncserver).
static constexpr std::array<int, 10> jpegQuality { 5, 10, 15, 25, 37, 50, 60, 70, 75, 80 };

} // namespace Tight

static void appendU8(Vector<uint8_t>& buffer, uint8_t value)
{
    buffer.append(value);
}

static void appendU16(Vector<uint8_t>& buffer, uint16_t value)
{
    buffer.append(static_cast<uint8_t>(value >> 8));
    buffer.append(static_cast<uint8_t>(value));
}

static void appendU32(Vector<uint8_t>& buffer, uint32_t value)
{
    appendU16(buffer, value >> 16);
    appendU16(buffer, value);
}

static void appendCompactLength(Vector<uint8_t>& buffer, size_t length)
{
    buffer.append(static_cast<uint8_t>((length & 0x7f) | (length >= 0x80 ? 0x80 : 0)));
    if (length >= 0x80) {
        buffer.append(static_cast<uint8_t>(((length >> 7) & 0x7f) | (length >= 0x4000 ? 0x80 : 0)));
        if (length >= 0x4000)
            buffer.append(static_cast<uint8_t>(length >> 14));
    }
}

static void appendRectangleHeader(Vector<uint8_t>& buffer, const WebCore::IntRect& rect)
{
    appendU16(buffer, rect.x());
    appendU16(buffer, rect.y());
    appendU16(buffer, rect.width());
    appendU16(buffer, rect.height());
    appendU32(buffer, static_cast<uint32_t>(Tight::encoding));
}

// Source pixels as 0x00RRGGBB (the shadow framebuffer is BGRA in memory, little endian).
static uint32_t rgbAt(std::span<const uint8_t> row, unsigned x)
{
    return static_cast<uint32_t>(row[x * 4]) | (static_cast<uint32_t>(row[x * 4 + 1]) << 8) | (static_cast<uint32_t>(row[x * 4 + 2]) << 16);
}

RFBTightEncoder::RFBTightEncoder() = default;

RFBTightEncoder::~RFBTightEncoder() = default;

void RFBTightEncoder::setCompressionLevel(unsigned level)
{
    // Higher zlib levels cost a lot of CPU on embedded devices for little gain.
    m_compressionLevel = std::min(level, 6u);
}

RFBTightEncoder::Stats RFBTightEncoder::takeStats()
{
    return std::exchange(m_stats, { });
}

void RFBTightEncoder::setQualityLevel(std::optional<unsigned> level)
{
    m_qualityLevel = level ? std::optional<unsigned>(std::min(*level, 9u)) : std::nullopt;
}

unsigned RFBTightEncoder::encode(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, std::span<const WebCore::IntRect> rects, const RFBPixelConverter& converter)
{
    Vector<WebCore::IntRect> subrectangles;
    for (const auto& rect : rects) {
        for (int x = rect.x(); x < rect.maxX(); x += Tight::maxRectangleWidth) {
            int width = std::min(Tight::maxRectangleWidth, rect.maxX() - x);
            int rowsPerSubrectangle = std::max(1, Tight::maxRectanglePixels / width);
            for (int y = rect.y(); y < rect.maxY(); y += rowsPerSubrectangle)
                subrectangles.append({ x, y, width, std::min(rowsPerSubrectangle, rect.maxY() - y) });
        }
    }

    // Every sub-rectangle is encoded independently (zlib streams are reset for
    // each of them), so they can be encoded in parallel and appended in order.
    Vector<Vector<uint8_t>> encoded(subrectangles.size());
    Vector<Kind> kinds(subrectangles.size());
    screencastParallelFor(subrectangles.size(), [&](size_t index) {
        kinds[index] = encodeSubrectangle(encoded[index], framebuffer, subrectangles[index], converter);
    });

    for (size_t i = 0; i < subrectangles.size(); ++i) {
        output.append(encoded[i].span());
        switch (kinds[i]) {
        case Kind::Fill:
            ++m_stats.fills;
            break;
        case Kind::Palette:
            ++m_stats.palettes;
            break;
        case Kind::FullColor:
            ++m_stats.fullColors;
            break;
        case Kind::Jpeg:
            ++m_stats.jpegs;
            break;
        }
    }
    return subrectangles.size();
}

RFBTightEncoder::Kind RFBTightEncoder::encodeSubrectangle(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, const WebCore::IntRect& rect, const RFBPixelConverter& converter) const
{
    // Collect up to maxPaletteColors distinct colors; stop as soon as there are more.
    std::array<uint32_t, Tight::maxPaletteColors> palette;
    unsigned colorCount = 0;
    bool tooManyColors = false;
    for (int y = rect.y(); y < rect.maxY() && !tooManyColors; ++y) {
        auto row = framebuffer.row(y, rect.x(), rect.width());
        uint32_t previous = colorCount ? palette[0] : ~0u;
        for (int x = 0; x < rect.width(); ++x) {
            uint32_t color = rgbAt(row, x);
            if (color == previous)
                continue;
            previous = color;
            bool known = false;
            for (unsigned i = 0; i < colorCount; ++i) {
                if (palette[i] == color) {
                    known = true;
                    break;
                }
            }
            if (known)
                continue;
            if (colorCount == Tight::maxPaletteColors) {
                tooManyColors = true;
                break;
            }
            palette[colorCount++] = color;
        }
    }

    appendRectangleHeader(output, rect);
    if (colorCount == 1) {
        appendFill(output, palette[0], converter);
        return Kind::Fill;
    }

    if (!tooManyColors) {
        appendPalette(output, framebuffer, rect, std::span { palette }.first(colorCount), converter);
        return Kind::Palette;
    }

    // JPEG needs a true color client format of at least 16 bits per pixel.
    if (m_qualityLevel && converter.bytesPerPixel() >= 2 && appendJPEG(output, framebuffer, rect))
        return Kind::Jpeg;

    appendFullColor(output, framebuffer, rect, converter);
    return Kind::FullColor;
}

static uint32_t clientPixel(uint32_t rgb, const RFBPixelConverter& converter)
{
    return converter.pixel(rgb >> 16, (rgb >> 8) & 0xff, rgb & 0xff);
}

void RFBTightEncoder::appendFill(Vector<uint8_t>& output, uint32_t rgb, const RFBPixelConverter& converter) const
{
    appendU8(output, Tight::fillControl);
    size_t offset = output.size();
    output.grow(offset + converter.compactBytesPerPixel());
    converter.writePixel(clientPixel(rgb, converter), output.mutableSpan().subspan(offset).data(), true);
}

void RFBTightEncoder::appendPalette(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, const WebCore::IntRect& rect, std::span<const uint32_t> palette, const RFBPixelConverter& converter) const
{
    bool mono = palette.size() == 2;
    auto stream = mono ? Stream::Mono : Stream::Indexed;
    size_t controlOffset = output.size();
    appendU8(output, Tight::explicitFilter | (static_cast<uint8_t>(stream) << 4));
    appendU8(output, Tight::paletteFilter);
    appendU8(output, palette.size() - 1);
    for (auto color : palette) {
        size_t offset = output.size();
        output.grow(offset + converter.compactBytesPerPixel());
        converter.writePixel(clientPixel(color, converter), output.mutableSpan().subspan(offset).data(), true);
    }

    auto indexOf = [&](uint32_t color) -> uint8_t {
        for (size_t i = 0; i < palette.size(); ++i) {
            if (palette[i] == color)
                return i;
        }
        RELEASE_ASSERT_NOT_REACHED();
    };

    // Mono: 1 bit per pixel, most significant bit first, rows padded to a byte. Otherwise 1 byte per pixel.
    size_t rowBytes = mono ? (rect.width() + 7) / 8 : rect.width();
    Vector<uint8_t> data(rowBytes * rect.height());
    zeroSpan(data.mutableSpan());
    for (int y = 0; y < rect.height(); ++y) {
        auto row = framebuffer.row(rect.y() + y, rect.x(), rect.width());
        auto destination = data.mutableSpan().subspan(y * rowBytes, rowBytes);
        uint32_t previousColor = palette[0];
        uint8_t previousIndex = 0;
        for (int x = 0; x < rect.width(); ++x) {
            uint32_t color = rgbAt(row, x);
            if (color != previousColor) {
                previousColor = color;
                previousIndex = indexOf(color);
            }
            if (mono) {
                if (previousIndex)
                    destination[x / 8] |= 0x80 >> (x % 8);
            } else
                destination[x] = previousIndex;
        }
    }
    appendCompressedData(output, controlOffset, stream, data.span());
}

void RFBTightEncoder::appendFullColor(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, const WebCore::IntRect& rect, const RFBPixelConverter& converter) const
{
    size_t controlOffset = output.size();
    appendU8(output, static_cast<uint8_t>(Stream::FullColor) << 4);
    size_t rowBytes = static_cast<size_t>(rect.width()) * converter.compactBytesPerPixel();
    Vector<uint8_t> data(rowBytes * rect.height());
    for (int y = 0; y < rect.height(); ++y)
        converter.convertRow(data.mutableSpan().subspan(y * rowBytes, rowBytes), framebuffer.row(rect.y() + y, rect.x(), rect.width()), rect.width(), true);
    appendCompressedData(output, controlOffset, Stream::FullColor, data.span());
}

bool RFBTightEncoder::appendJPEG(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, const WebCore::IntRect& rect) const
{
    auto pixels = framebuffer.row(rect.y(), rect.x(), rect.width());
    SkPixmap pixmap(SkImageInfo::Make(rect.width(), rect.height(), kBGRA_8888_SkColorType, kOpaque_SkAlphaType), pixels.data(), framebuffer.stride);
    SkJpegEncoder::Options options;
    options.fQuality = Tight::jpegQuality[*m_qualityLevel];
    options.fDownsample = *m_qualityLevel >= 8 ? SkJpegEncoder::Downsample::k444 : SkJpegEncoder::Downsample::k420;

    SkDynamicMemoryWStream stream;
    if (!SkJpegEncoder::Encode(&stream, pixmap, options))
        return false;

    size_t size = stream.bytesWritten();
    appendU8(output, Tight::jpegControl);
    appendCompactLength(output, size);
    size_t offset = output.size();
    output.grow(offset + size);
    stream.copyTo(output.mutableSpan().subspan(offset).data());
    return true;
}

namespace {

// One deflate stream per thread, reset for every rectangle.
class ThreadDeflater {
public:
    ~ThreadDeflater()
    {
        if (m_level >= 0)
            deflateEnd(&m_stream);
    }

    z_stream& stream(int level)
    {
        if (m_level < 0) {
            zeroBytes(m_stream);
            if (deflateInit(&m_stream, level) != Z_OK)
                RELEASE_ASSERT_NOT_REACHED();
            m_level = level;
        } else {
            deflateReset(&m_stream);
            if (m_level != level) {
                deflateParams(&m_stream, level, Z_DEFAULT_STRATEGY);
                m_level = level;
            }
        }
        return m_stream;
    }

private:
    z_stream m_stream;
    int m_level { -1 };
};

} // namespace

void RFBTightEncoder::appendCompressedData(Vector<uint8_t>& output, size_t controlOffset, Stream streamID, std::span<const uint8_t> data) const
{
    // Tiny payloads are sent uncompressed, without a length.
    if (data.size() < Tight::minCompressedDataSize) {
        output.append(data);
        return;
    }

    // Ask the client to reset its zlib stream: every rectangle is compressed
    // independently, which allows encoding rectangles in parallel.
    output[controlOffset] |= 1 << static_cast<uint8_t>(streamID);

    static thread_local ThreadDeflater deflater;
    auto& stream = deflater.stream(m_compressionLevel);
    Vector<uint8_t> compressed(deflateBound(&stream, data.size()) + 16);
    stream.next_in = const_cast<Bytef*>(data.data());
    stream.avail_in = data.size();
    stream.next_out = compressed.mutableSpan().data();
    stream.avail_out = compressed.size();
    int result = deflate(&stream, Z_SYNC_FLUSH);
    RELEASE_ASSERT(result == Z_OK && !stream.avail_in);
    size_t compressedSize = compressed.size() - stream.avail_out;

    appendCompactLength(output, compressedSize);
    output.append(compressed.span().first(compressedSize));
}

} // namespace WebKit
