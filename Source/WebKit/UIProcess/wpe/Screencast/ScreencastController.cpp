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
#include "ScreencastController.h"

#include "ScreencastParallel.h"
#include <cmath>
#include <wpe/wpe-platform.h>
#include <wtf/MonotonicTime.h>
#include <wtf/RunLoop.h>
#include <wtf/StdLibExtras.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GSpanExtras.h>
#include <wtf/glib/GUniquePtr.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ScreencastController);

// Dropping what may be the last reference to a WPEBuffer from a WPEView buffer
// signal handler can destroy the buffer while the platform still uses it after
// emitting the signal (e.g. the Wayland explicit-sync release path), so buffer
// references are always released later from the run loop.
static void releaseBufferLater(GRefPtr<WPEBuffer>&& buffer)
{
    if (!buffer)
        return;

    RunLoop::currentSingleton().dispatch([buffer = WTF::move(buffer)] { });
}

Ref<ScreencastController> ScreencastController::create(WPEView* view)
{
    return adoptRef(*new ScreencastController(view));
}

ScreencastController::ScreencastController(WPEView* view)
    : m_view(view)
{
    g_signal_connect_after(m_view, "buffer-rendered", G_CALLBACK(+[](WPEView*, WPEBuffer* buffer, gpointer userData) {
        static_cast<ScreencastController*>(userData)->bufferRendered(buffer);
    }), this);
    // Not an "after" handler: the screencast must be able to read a released
    // buffer before AcceleratedBackingStore (whose handler is connected later)
    // hands it back to the web process.
    g_signal_connect(m_view, "buffer-released", G_CALLBACK(+[](WPEView*, WPEBuffer* buffer, gpointer userData) {
        static_cast<ScreencastController*>(userData)->bufferReleased(buffer);
    }), this);
}

ScreencastController::~ScreencastController()
{
    invalidate();
}

void ScreencastController::invalidate()
{
    if (!m_view)
        return;

    g_signal_handlers_disconnect_by_data(m_view, this);
    m_view = nullptr;
    releaseBufferLater(std::exchange(m_lastBuffer, nullptr));
    m_submittedDamage.clear();
    m_shadow = nullptr;

    for (auto& observer : copyToVector(m_observers)) {
        if (observer)
            observer->screencastControllerInvalidated();
    }
}

void ScreencastController::willRenderBuffer(WPEBuffer* buffer, std::span<const WebCore::IntRect> damage)
{
    // No damage rectangles means the whole buffer changed.
    WebCore::Region region;
    if (damage.empty())
        region = WebCore::IntRect { 0, 0, wpe_buffer_get_width(buffer), wpe_buffer_get_height(buffer) };
    else {
        for (const auto& rect : damage)
            region.unite(rect);
    }

    // Damage is relative to the previous submitted frame; if a submitted frame is
    // never presented its damage carries over to the next one.
    WebCore::Region pending;
    for (auto& submitted : std::exchange(m_submittedDamage, { }).values())
        pending.unite(submitted);
    pending.unite(region);
    m_submittedDamage.set(buffer, WTF::move(pending));
}

void ScreencastController::bufferRendered(WPEBuffer* buffer)
{
    WebCore::IntSize size { wpe_buffer_get_width(buffer), wpe_buffer_get_height(buffer) };
    WebCore::IntRect bounds { { }, size };

    // Without damage information from the hook, assume the whole frame changed.
    auto damage = m_submittedDamage.take(buffer);
    if (damage.isEmpty() || size != m_lastFrameSize)
        damage = bounds;
    damage.intersect(bounds);

    // The presented buffer contents stay stable until the buffer is released,
    // so keeping a reference is enough; pixels are only read back when a client
    // actually needs them.
    releaseBufferLater(std::exchange(m_lastBuffer, GRefPtr<WPEBuffer> { buffer }));
    m_lastFrameSize = size;
    m_lastFrameDamage = damage;
    // Without a shadow framebuffer the next capture is a full one anyway.
    if (m_shadow)
        m_uncapturedDamage.unite(damage);
    ++m_frameSequence;
    ++m_captureStats.presentedFrames;

    for (auto& observer : copyToVector(m_observers)) {
        if (observer)
            observer->screencastFrameAvailable();
    }
}

void ScreencastController::bufferReleased(WPEBuffer* buffer)
{
    // A released buffer is handed back to the web process, which renders the next
    // frame into it, so its contents must not be read anymore.
    if (buffer != m_lastBuffer.get())
        return;

    // DMA-BUF buffers are released once a newer buffer replaced them, so the
    // pending damage is captured from that one when it's presented. Compositors
    // may release SHM buffers right after copying them though, while they are
    // still the latest frame, so capture what's pending before it's too late.
    if (WPE_IS_BUFFER_SHM(buffer) && !m_observers.isEmptyIgnoringNullReferences())
        captureDamage();

    releaseBufferLater(std::exchange(m_lastBuffer, nullptr));
}

WebCore::IntSize ScreencastController::frameSize() const
{
    if (!m_lastFrameSize.isEmpty())
        return m_lastFrameSize;

    if (!m_view)
        return { };

    double scale = wpe_view_get_scale(m_view);
    return { static_cast<int>(std::ceil(wpe_view_get_width(m_view) * scale)), static_cast<int>(std::ceil(wpe_view_get_height(m_view) * scale)) };
}

bool ScreencastController::captureDamage()
{
    if (m_shadow && m_uncapturedDamage.isEmpty())
        return true;

    if (!m_lastBuffer)
        return false;

    unsigned width = wpe_buffer_get_width(m_lastBuffer.get());
    unsigned height = wpe_buffer_get_height(m_lastBuffer.get());
    if (!width || !height)
        return false;

    size_t shadowStride = static_cast<size_t>(width) * 4;
    if (!m_shadow || m_shadowSize != WebCore::IntSize(width, height)) {
        m_shadowSize = { static_cast<int>(width), static_cast<int>(height) };
        m_shadow = FrameData::create(shadowStride * height);
        zeroSpan(m_shadow->pixels.mutableSpan());
        m_uncapturedDamage = WebCore::IntRect { { }, m_shadowSize };
    } else if (!m_shadow->hasOneRef()) {
        // Encoders on other threads still read the current pixels: copy on write.
        Ref copy = FrameData::create(m_shadow->pixels.size());
        static constexpr size_t bytesPerChunk = 1024 * 1024;
        auto source = m_shadow->pixels.span();
        auto destination = copy->pixels.mutableSpan();
        size_t chunkCount = (source.size() + bytesPerChunk - 1) / bytesPerChunk;
        screencastParallelFor(chunkCount, [&](size_t index) {
            size_t offset = index * bytesPerChunk;
            size_t length = std::min(bytesPerChunk, source.size() - offset);
            memcpySpan(destination.subspan(offset, length), source.subspan(offset, length));
        });
        m_shadow = WTF::move(copy);
    }

    auto captureStart = MonotonicTime::now();
    GUniqueOutPtr<GError> error;
    GBytes* pixels = wpe_buffer_import_to_pixels(m_lastBuffer.get(), &error.outPtr());
    if (!pixels) {
        g_warning("Screencast: failed to import buffer to pixels: %s", error ? error->message : "unknown error");
        return false;
    }

    // The bytes are owned by the buffer and may be replaced by a later import.
    GRefPtr<GBytes> protectedPixels = pixels;
    auto source = WTF::span(protectedPixels);
    // SHM buffers know their stride; imported DMA-BUFs are mapped with height * stride bytes.
    size_t sourceStride = WPE_IS_BUFFER_SHM(m_lastBuffer.get()) ? wpe_buffer_shm_get_stride(WPE_BUFFER_SHM(m_lastBuffer.get())) : source.size() / height;
    if (sourceStride < width * 4 || source.size() < sourceStride * (height - 1) + width * 4) {
        g_warning("Screencast: unexpected buffer stride %zu for width %u", sourceStride, width);
        return false;
    }

    // Copy only the damaged areas, row by row: sequential copies are the least
    // slow way to read from (often uncached) buffer mappings. Reads from such
    // mappings are latency bound, so bands of rows are copied in parallel.
    static constexpr int rowsPerBand = 16;
    uint64_t capturedPixels = 0;
    m_uncapturedDamage.intersect(WebCore::IntRect { { }, m_shadowSize });
    Vector<WebCore::IntRect> bands;
    for (const auto& rect : m_uncapturedDamage.rects()) {
        for (int y = rect.y(); y < rect.maxY(); y += rowsPerBand)
            bands.append({ rect.x(), y, rect.width(), std::min(rowsPerBand, rect.maxY() - y) });
        capturedPixels += static_cast<uint64_t>(rect.width()) * rect.height();
    }
    auto shadow = m_shadow->pixels.mutableSpan();
    screencastParallelFor(bands.size(), [&](size_t index) {
        const auto& band = bands[index];
        size_t rowOffset = static_cast<size_t>(band.x()) * 4;
        size_t rowLength = static_cast<size_t>(band.width()) * 4;
        for (int y = band.y(); y < band.maxY(); ++y)
            memcpySpan(shadow.subspan(y * shadowStride + rowOffset, rowLength), source.subspan(y * sourceStride + rowOffset, rowLength));
    });
    m_uncapturedDamage = { };

    auto captureTime = MonotonicTime::now() - captureStart;
    ++m_captureStats.captures;
    m_captureStats.capturedPixels += capturedPixels;
    m_captureStats.captureTime += captureTime;
    m_captureStats.maxCaptureTime = std::max(m_captureStats.maxCaptureTime, captureTime);
    return true;
}

std::optional<ScreencastController::Framebuffer> ScreencastController::updateFramebuffer()
{
    if (!captureDamage() || !m_shadow)
        return std::nullopt;

    return Framebuffer { m_shadow, m_shadow->pixels.span(), static_cast<unsigned>(m_shadowSize.width()), static_cast<unsigned>(m_shadowSize.height()), static_cast<unsigned>(m_shadowSize.width()) * 4 };
}

std::span<const uint8_t> ScreencastController::Framebuffer::row(unsigned y, unsigned x, unsigned length) const
{
    return data.subspan(static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4, static_cast<size_t>(length) * 4);
}

void ScreencastController::addObserver(Observer& observer)
{
    m_observers.add(observer);
}

void ScreencastController::removeObserver(Observer& observer)
{
    m_observers.remove(observer);
    if (m_observers.isEmptyIgnoringNullReferences()) {
        // Nobody watches: drop the shadow framebuffer (it's recreated, fully
        // captured, for the next client) and stop accumulating damage.
        m_shadow = nullptr;
        m_uncapturedDamage = { };
    }
}

} // namespace WebKit
