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

#include <WebCore/IntRect.h>
#include <WebCore/IntSize.h>
#include <WebCore/Region.h>
#include <span>
#include <wtf/HashMap.h>
#include <wtf/RefCounted.h>
#include <wtf/Seconds.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/Vector.h>
#include <wtf/WeakHashSet.h>
#include <wtf/WeakPtr.h>
#include <wtf/glib/GRefPtr.h>

typedef struct _WPEView WPEView;
typedef struct _WPEBuffer WPEBuffer;

namespace WebKit {

// Observes a WPEView (through public WPEPlatform API, plus the optional damage
// hook) and keeps a CPU-side copy of the presented frames for screencast frontends.
//
// Only the damaged areas of a presented buffer are read back (GPU buffer
// mappings are often uncached and slow to read), into a "shadow" framebuffer in
// regular memory from which the frontends encode.
class ScreencastController final : public RefCounted<ScreencastController>, public CanMakeWeakPtr<ScreencastController> {
    WTF_MAKE_TZONE_ALLOCATED(ScreencastController);
public:
    static Ref<ScreencastController> create(WPEView*);
    ~ScreencastController();

    class Observer : public CanMakeWeakPtr<Observer> {
    public:
        virtual ~Observer() = default;
        virtual void ref() const = 0;
        virtual void deref() const = 0;
        // A new frame was presented; its damage is available from lastFrameDamage().
        virtual void screencastFrameAvailable() = 0;
        virtual void screencastControllerInvalidated() = 0;
    };

    // Pixel storage of a shadow framebuffer. Shared (immutable) with encoders
    // running on other threads; the controller copies it before modifying it
    // while it's shared.
    class FrameData final : public ThreadSafeRefCounted<FrameData> {
    public:
        static Ref<FrameData> create(size_t size) { return adoptRef(*new FrameData(size)); }
        Vector<uint8_t> pixels;

    private:
        explicit FrameData(size_t size)
            : pixels(size)
        {
        }
    };

    // A snapshot of the shadow framebuffer: BGRA (little-endian 0xAARRGGBB).
    // It keeps its pixels alive and can be used from any thread.
    struct Framebuffer {
        RefPtr<FrameData> storage;
        std::span<const uint8_t> data;
        unsigned width { 0 };
        unsigned height { 0 };
        unsigned stride { 0 };

        WebCore::IntRect bounds() const { return { 0, 0, static_cast<int>(width), static_cast<int>(height) }; }
        std::span<const uint8_t> row(unsigned y, unsigned x, unsigned width) const;
    };

    WPEView* view() const { return m_view; }
    bool isValid() const { return !!m_view; }

    uint64_t frameSequence() const { return m_frameSequence; }
    // Whether a frame has been presented already (its contents may be unavailable meanwhile).
    bool hasFrame() const { return !m_lastFrameSize.isEmpty(); }
    WebCore::IntSize frameSize() const;

    // Damage of the most recently presented frame, in frame (device pixel) coordinates.
    const WebCore::Region& lastFrameDamage() const { return m_lastFrameDamage; }

    // Brings the shadow framebuffer up to date with the latest presented frame.
    // Returns nullopt if that's not possible right now (e.g. the latest buffer was
    // already released); observers are notified again when a new frame arrives.
    std::optional<Framebuffer> updateFramebuffer();

    // Damage hook: called right before |buffer| is handed to the platform for presentation.
    void willRenderBuffer(WPEBuffer*, std::span<const WebCore::IntRect> damage);

    struct CaptureStats {
        unsigned presentedFrames { 0 };
        unsigned captures { 0 };
        uint64_t capturedPixels { 0 };
        Seconds captureTime;
        Seconds maxCaptureTime;
    };
    // Returns the statistics gathered since the last call.
    CaptureStats takeCaptureStats() { return std::exchange(m_captureStats, { }); }

    void addObserver(Observer&);
    void removeObserver(Observer&);

    void invalidate();

private:
    explicit ScreencastController(WPEView*);

    void bufferRendered(WPEBuffer*);
    void bufferReleased(WPEBuffer*);
    bool captureDamage();

    WPEView* m_view { nullptr };
    GRefPtr<WPEBuffer> m_lastBuffer;
    WebCore::IntSize m_lastFrameSize;
    uint64_t m_frameSequence { 0 };
    WebCore::Region m_lastFrameDamage;

    // Damage reported by the hook for buffers submitted but not yet presented.
    HashMap<WPEBuffer*, WebCore::Region> m_submittedDamage;

    // Shadow framebuffer and the areas of it that are older than the latest frame.
    RefPtr<FrameData> m_shadow;
    WebCore::IntSize m_shadowSize;
    WebCore::Region m_uncapturedDamage;

    WeakHashSet<Observer> m_observers;
    CaptureStats m_captureStats;
};

} // namespace WebKit
