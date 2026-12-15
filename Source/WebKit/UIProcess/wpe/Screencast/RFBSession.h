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
#include "RFBTightEncoder.h"
#include "RFBTransport.h"
#include "RFBZRLEEncoder.h"
#include "ScreencastController.h"
#include "ScreencastInputInjector.h"
#include <array>
#include <memory>
#include <wtf/Function.h>
#include <wtf/MonotonicTime.h>
#include <wtf/RefCounted.h>
#include <wtf/RunLoop.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/WorkQueue.h>
#include <wtf/text/CString.h>

namespace WebKit {

// Server side of one RFB (VNC) connection, RFC 6143. Transport agnostic.
class RFBSession final : public RefCounted<RFBSession>, public RFBTransport::Client, public ScreencastController::Observer {
    WTF_MAKE_TZONE_ALLOCATED(RFBSession);
public:
    static Ref<RFBSession> create(Ref<RFBTransport>&&, ScreencastController&, Function<void(RFBSession&)>&& closeHandler);
    ~RFBSession();

    void ref() const final { RefCounted::ref(); }
    void deref() const final { RefCounted::deref(); }

    void start();
    void close();

private:
    RFBSession(Ref<RFBTransport>&&, ScreencastController&, Function<void(RFBSession&)>&&);

    // RFBTransport::Client.
    void transportDidReceiveData(std::span<const uint8_t>) final;
    void transportDidDrainOutput() final;
    void transportDidClose() final;

    // ScreencastController::Observer.
    void screencastFrameAvailable() final;
    void screencastControllerInvalidated() final;

    enum class State : uint8_t { ProtocolVersion, SecurityType, VNCAuthResponse, ClientInit, WaitingForFirstFrame, Normal, Closed };

    // Returns the number of bytes consumed, 0 when more data is needed.
    size_t processProtocolVersion(std::span<const uint8_t>);
    void processInput();
    size_t processSecurityType(std::span<const uint8_t>);
    size_t processVNCAuthResponse(std::span<const uint8_t>);
    size_t processClientInit(std::span<const uint8_t>);
    size_t processClientMessage(std::span<const uint8_t>);

    void sendVNCAuthChallenge();
    void sendSecurityResult(bool succeeded, ASCIILiteral failureReason = { });
    void sendServerInit();
    void setPixelFormat(const RFBPixelFormat&);
    void setEncodings(std::span<const uint8_t>);
    void framebufferUpdateRequested(bool incremental);
    void maybeSendFramebufferUpdate();
    void didFinishEncoding(Vector<uint8_t>&&, unsigned rectangleCount, Seconds encodeTime);

    class EncodingContext;
    struct EncodingJob;
    // Runs on the encoding queue. Returns the FramebufferUpdate message and its number of rectangles.
    static std::pair<Vector<uint8_t>, unsigned> encodeFramebufferUpdate(EncodingContext&, const EncodingJob&);
    void logStats();

    Ref<RFBTransport> m_transport;
    WeakPtr<ScreencastController> m_controller;
    std::unique_ptr<ScreencastInputInjector> m_inputInjector; // Null in view-only mode.
    Function<void(RFBSession&)> m_closeHandler;
    State m_state { State::ProtocolVersion };
    unsigned m_protocolMinorVersion { 8 };
    uint8_t m_securityType { 0 };
    UTF8CString m_password;
    std::array<uint8_t, 16> m_challenge { };
    Vector<uint8_t> m_input;

    RFBPixelConverter m_converter;

    bool m_supportsDesktopSize { false };
    // Encoding happens on a background queue. Everything the encoding job needs
    // that outlives one update (the encoders and their zlib streams) lives in
    // this thread safe context, so the job never touches the session itself.
    // The session only changes it while no job is in flight.
    enum class UpdateEncoding : uint8_t { Raw, Tight, Zrle, Zlib };
    class EncodingContext final : public ThreadSafeRefCounted<EncodingContext> {
    public:
        static Ref<EncodingContext> create(RFBSession& session) { return adoptRef(*new EncodingContext(session)); }

        // Main thread only; cleared when the session is destroyed.
        RFBSession* session;

        UpdateEncoding encoding { UpdateEncoding::Raw };
        std::unique_ptr<RFBTightEncoder> tightEncoder;
        // Each zlib based encoding has its own stream for the whole connection.
        std::unique_ptr<RFBZRLEEncoder> zrleEncoder;
        std::unique_ptr<RFBZRLEEncoder> zlibEncoder;

    private:
        explicit EncodingContext(RFBSession& session)
            : session(&session)
        {
        }
    };
    Ref<EncodingContext> m_encodingContext;
    RefPtr<WorkQueue> m_encodingQueue;
    bool m_encodingInFlight { false };
    unsigned m_framebufferWidth { 0 };
    unsigned m_framebufferHeight { 0 };
    // Size of the frame the last update was made from (may differ from the
    // client's framebuffer size for clients without DesktopSize support).
    WebCore::IntSize m_lastSentFrameSize;

    bool m_updateRequested { false };
    bool m_fullUpdateRequested { false };
    // Areas changed since the last update sent to this client, in frame coordinates.
    WebCore::Region m_dirtyRegion;

    struct UpdateStats {
        unsigned updates { 0 };
        unsigned rectangles { 0 };
        uint64_t bytes { 0 };
        Seconds encodeTime;
        Seconds maxEncodeTime;
        Seconds outputBlockedTime;
    };
    UpdateStats m_stats;
    std::optional<MonotonicTime> m_outputBlockedSince;
    MonotonicTime m_statsStart;
    std::unique_ptr<RunLoop::Timer> m_statsTimer;

    // WEBKIT_SCREENCAST_MAX_FPS: when the last update started, and the timer
    // retrying once the minimum interval is over (damage accumulates meanwhile).
    MonotonicTime m_lastUpdateStart;
    std::unique_ptr<RunLoop::Timer> m_updateRateTimer;
};

} // namespace WebKit
