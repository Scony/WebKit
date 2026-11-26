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
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>

namespace WebKit {

// The RFB encodings built on a single zlib stream per connection:
// - ZRLE (16): 64x64 tiles, each raw, solid, packed palette, RLE or palette RLE.
// - Zlib (6): raw pixels.
//
// The stream is never reset, which normally makes compression sequential.
// Instead, independent chunks (tile rows, or bands of pixel rows) are
// compressed in parallel as raw deflate data ending in a sync flush and then
// concatenated, which is a valid continuation of the stream (as pigz does).
// They don't reference earlier data, which costs a little compression ratio.
class RFBZRLEEncoder {
    WTF_MAKE_TZONE_ALLOCATED(RFBZRLEEncoder);
public:
    enum class Encoding : int32_t { Zlib = 6, Zrle = 16 };
    explicit RFBZRLEEncoder(Encoding);

    // RFB compression level pseudo-encoding (0-9).
    void setCompressionLevel(unsigned);

    // Appends one rectangle (header included) per rect, which must be inside
    // the framebuffer. Returns the number of rectangles appended.
    unsigned encode(Vector<uint8_t>& output, const ScreencastController::Framebuffer&, std::span<const WebCore::IntRect>, const RFBPixelConverter&);

private:
    void encodeChunk(Vector<uint8_t>& output, const ScreencastController::Framebuffer&, const WebCore::IntRect&, const RFBPixelConverter&) const;

    Encoding m_encoding;
    unsigned m_compressionLevel { 1 };
    bool m_streamStarted { false };
};

} // namespace WebKit
