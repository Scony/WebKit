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
#include "RFBZRLEEncoder.h"

#include "ScreencastParallel.h"
#include <array>
#include <wtf/StdLibExtras.h>
#include <wtf/TZoneMallocInlines.h>
#include <zlib.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RFBZRLEEncoder);

namespace ZRLE {

static constexpr int tileSize = 64;
static constexpr unsigned maxPaletteSize = 127;
static constexpr unsigned maxPackedPaletteSize = 16;
static constexpr uint8_t rawSubencoding = 0;
static constexpr uint8_t solidSubencoding = 1;
static constexpr uint8_t plainRLESubencoding = 128;
// Rows of pixels per Zlib chunk.
static constexpr int zlibChunkRows = 64;

} // namespace ZRLE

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

RFBZRLEEncoder::RFBZRLEEncoder(Encoding encoding)
    : m_encoding(encoding)
{
}

void RFBZRLEEncoder::setCompressionLevel(unsigned level)
{
    // Higher zlib levels cost a lot of CPU on embedded devices for little gain.
    m_compressionLevel = std::min(level, 6u);
}

namespace {

// Raw deflate (no zlib header), one per thread, reset for every chunk.
class ThreadRawDeflater {
public:
    ~ThreadRawDeflater()
    {
        if (m_level >= 0)
            deflateEnd(&m_stream);
    }

    void compress(std::span<const uint8_t> data, int level, Vector<uint8_t>& output)
    {
        if (m_level < 0) {
            zeroBytes(m_stream);
            if (deflateInit2(&m_stream, level, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
                RELEASE_ASSERT_NOT_REACHED();
            m_level = level;
        } else {
            deflateReset(&m_stream);
            if (m_level != level) {
                deflateParams(&m_stream, level, Z_DEFAULT_STRATEGY);
                m_level = level;
            }
        }

        output.resize(deflateBound(&m_stream, data.size()) + 16);
        m_stream.next_in = const_cast<Bytef*>(data.data());
        m_stream.avail_in = data.size();
        m_stream.next_out = output.mutableSpan().data();
        m_stream.avail_out = output.size();
        // A sync flush ends the chunk on a byte boundary with a non-final block,
        // so chunks can be concatenated into one stream.
        int result = deflate(&m_stream, Z_SYNC_FLUSH);
        RELEASE_ASSERT(result == Z_OK && !m_stream.avail_in);
        output.shrink(output.size() - m_stream.avail_out);
    }

private:
    z_stream m_stream;
    int m_level { -1 };
};

// Small open addressing map from client pixel values to palette indices.
class Palette {
public:
    Palette() { m_slots.fill(-1); }

    // Returns false when the palette is full and the color is new.
    bool add(uint32_t color)
    {
        auto& slot = find(color);
        if (slot >= 0)
            return true;
        if (m_size == ZRLE::maxPaletteSize)
            return false;
        slot = m_size;
        m_colors[m_size++] = color;
        return true;
    }

    uint8_t indexOf(uint32_t color) { return find(color); }
    unsigned size() const { return m_size; }
    uint32_t color(unsigned index) const { return m_colors[index]; }

private:
    int16_t& find(uint32_t color)
    {
        unsigned hash = (color * 2654435761u) >> 24;
        while (true) {
            auto& slot = m_slots[hash];
            if (slot < 0 || m_colors[slot] == color)
                return slot;
            hash = (hash + 1) & 0xff;
        }
    }

    std::array<int16_t, 256> m_slots;
    std::array<uint32_t, ZRLE::maxPaletteSize> m_colors;
    unsigned m_size { 0 };
};

struct Run {
    uint32_t color;
    unsigned length;
};

static size_t runLengthSize(unsigned length)
{
    return (length - 1) / 255 + 1;
}

static void appendRunLength(Vector<uint8_t>& output, unsigned length)
{
    unsigned remaining = length - 1;
    for (; remaining >= 255; remaining -= 255)
        output.append(255);
    output.append(remaining);
}

static void appendCPixel(Vector<uint8_t>& output, uint32_t pixel, const RFBPixelConverter& converter)
{
    size_t offset = output.size();
    output.grow(offset + converter.cpixelSize());
    converter.writeCPixel(pixel, output.mutableSpan().subspan(offset).data());
}

static void encodeTile(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, const WebCore::IntRect& tile, const RFBPixelConverter& converter)
{
    unsigned pixelCount = tile.width() * tile.height();
    unsigned cpixelSize = converter.cpixelSize();

    // Client pixel values, runs and palette in one pass.
    std::array<uint32_t, ZRLE::tileSize * ZRLE::tileSize> pixels;
    Vector<Run, 64> runs;
    Palette palette;
    bool paletteOverflow = false;
    size_t runLengthBytes = 0;
    unsigned singlePixelRuns = 0;
    unsigned index = 0;
    for (int y = 0; y < tile.height(); ++y) {
        auto row = framebuffer.row(tile.y() + y, tile.x(), tile.width());
        for (int x = 0; x < tile.width(); ++x) {
            uint32_t pixel = converter.pixel(row[x * 4 + 2], row[x * 4 + 1], row[x * 4]);
            pixels[index++] = pixel;
            if (!runs.isEmpty() && runs.last().color == pixel) {
                ++runs.last().length;
                continue;
            }
            runs.append({ pixel, 1 });
            if (!paletteOverflow && !palette.add(pixel))
                paletteOverflow = true;
        }
    }
    for (const auto& run : runs) {
        runLengthBytes += runLengthSize(run.length);
        if (run.length == 1)
            ++singlePixelRuns;
    }

    if (!paletteOverflow && palette.size() == 1) {
        output.append(ZRLE::solidSubencoding);
        appendCPixel(output, pixels[0], converter);
        return;
    }

    // Pick the smallest representation.
    enum class Kind { Raw, PlainRLE, PackedPalette, PaletteRLE } kind = Kind::Raw;
    size_t bestSize = static_cast<size_t>(pixelCount) * cpixelSize;
    size_t plainRLESize = runs.size() * cpixelSize + runLengthBytes;
    if (plainRLESize < bestSize) {
        kind = Kind::PlainRLE;
        bestSize = plainRLESize;
    }
    unsigned bitsPerIndex = 0;
    if (!paletteOverflow) {
        size_t paletteBytes = palette.size() * cpixelSize;
        // Runs of length 1 only need the index byte, longer ones also their length.
        size_t paletteRLESize = paletteBytes + runs.size() + (runLengthBytes - singlePixelRuns);
        if (paletteRLESize < bestSize) {
            kind = Kind::PaletteRLE;
            bestSize = paletteRLESize;
        }
        if (palette.size() <= ZRLE::maxPackedPaletteSize) {
            bitsPerIndex = palette.size() <= 2 ? 1 : (palette.size() <= 4 ? 2 : 4);
            size_t packedSize = paletteBytes + static_cast<size_t>(tile.height()) * ((tile.width() * bitsPerIndex + 7) / 8);
            if (packedSize < bestSize) {
                kind = Kind::PackedPalette;
                bestSize = packedSize;
            }
        }
    }

    output.reserveCapacity(output.size() + bestSize + 1);
    switch (kind) {
    case Kind::Raw:
        output.append(ZRLE::rawSubencoding);
        for (unsigned i = 0; i < pixelCount; ++i)
            appendCPixel(output, pixels[i], converter);
        return;
    case Kind::PlainRLE:
        output.append(ZRLE::plainRLESubencoding);
        for (const auto& run : runs) {
            appendCPixel(output, run.color, converter);
            appendRunLength(output, run.length);
        }
        return;
    case Kind::PaletteRLE:
        output.append(ZRLE::plainRLESubencoding + palette.size());
        for (unsigned i = 0; i < palette.size(); ++i)
            appendCPixel(output, palette.color(i), converter);
        for (const auto& run : runs) {
            uint8_t paletteIndex = palette.indexOf(run.color);
            if (run.length == 1) {
                output.append(paletteIndex);
                continue;
            }
            output.append(paletteIndex | 0x80);
            appendRunLength(output, run.length);
        }
        return;
    case Kind::PackedPalette: {
        output.append(palette.size());
        for (unsigned i = 0; i < palette.size(); ++i)
            appendCPixel(output, palette.color(i), converter);
        index = 0;
        for (int y = 0; y < tile.height(); ++y) {
            uint8_t byte = 0;
            unsigned bits = 0;
            for (int x = 0; x < tile.width(); ++x) {
                byte = (byte << bitsPerIndex) | palette.indexOf(pixels[index++]);
                bits += bitsPerIndex;
                if (bits == 8) {
                    output.append(byte);
                    byte = 0;
                    bits = 0;
                }
            }
            // Rows are padded to a byte, most significant bits first.
            if (bits)
                output.append(static_cast<uint8_t>(byte << (8 - bits)));
        }
        return;
    }
    }
}

} // namespace

void RFBZRLEEncoder::encodeChunk(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, const WebCore::IntRect& chunk, const RFBPixelConverter& converter) const
{
    // Uncompressed chunk data: for ZRLE a row of tiles, for Zlib rows of pixels.
    Vector<uint8_t> data;
    if (m_encoding == Encoding::Zrle) {
        for (int x = chunk.x(); x < chunk.maxX(); x += ZRLE::tileSize)
            encodeTile(data, framebuffer, { x, chunk.y(), std::min(ZRLE::tileSize, chunk.maxX() - x), chunk.height() }, converter);
    } else {
        size_t rowBytes = static_cast<size_t>(chunk.width()) * converter.bytesPerPixel();
        data.grow(rowBytes * chunk.height());
        for (int y = 0; y < chunk.height(); ++y)
            converter.convertRow(data.mutableSpan().subspan(y * rowBytes, rowBytes), framebuffer.row(chunk.y() + y, chunk.x(), chunk.width()), chunk.width());
    }

    static thread_local ThreadRawDeflater deflater;
    deflater.compress(data.span(), m_compressionLevel, output);
}

unsigned RFBZRLEEncoder::encode(Vector<uint8_t>& output, const ScreencastController::Framebuffer& framebuffer, std::span<const WebCore::IntRect> rects, const RFBPixelConverter& converter)
{
    struct Chunk {
        size_t rectIndex;
        WebCore::IntRect rect;
    };
    int chunkRows = m_encoding == Encoding::Zrle ? ZRLE::tileSize : ZRLE::zlibChunkRows;
    Vector<Chunk> chunks;
    for (size_t i = 0; i < rects.size(); ++i) {
        const auto& rect = rects[i];
        for (int y = rect.y(); y < rect.maxY(); y += chunkRows)
            chunks.append({ i, { rect.x(), y, rect.width(), std::min(chunkRows, rect.maxY() - y) } });
    }

    Vector<Vector<uint8_t>> compressed(chunks.size());
    screencastParallelFor(chunks.size(), [&](size_t index) {
        encodeChunk(compressed[index], framebuffer, chunks[index].rect, converter);
    });

    size_t chunkIndex = 0;
    for (size_t i = 0; i < rects.size(); ++i) {
        const auto& rect = rects[i];
        appendU16(output, rect.x());
        appendU16(output, rect.y());
        appendU16(output, rect.width());
        appendU16(output, rect.height());
        appendU32(output, static_cast<uint32_t>(m_encoding));

        size_t lengthOffset = output.size();
        appendU32(output, 0);
        size_t dataStart = output.size();
        if (!m_streamStarted) {
            // zlib header (deflate, 32K window, no dictionary) at the start of the stream.
            output.append(0x78);
            output.append(0x01);
            m_streamStarted = true;
        }
        for (; chunkIndex < chunks.size() && chunks[chunkIndex].rectIndex == i; ++chunkIndex)
            output.append(compressed[chunkIndex].span());

        uint32_t length = output.size() - dataStart;
        output[lengthOffset] = length >> 24;
        output[lengthOffset + 1] = length >> 16;
        output[lengthOffset + 2] = length >> 8;
        output[lengthOffset + 3] = length;
    }
    return rects.size();
}

} // namespace WebKit
