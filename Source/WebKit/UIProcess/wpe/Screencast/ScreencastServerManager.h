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
#include <memory>
#include <optional>
#include <span>
#include <wtf/NeverDestroyed.h>
#include <wtf/Ref.h>
#include <wtf/Seconds.h>
#include <wtf/Vector.h>
#include <wtf/text/CString.h>

typedef struct _WPEView WPEView;
typedef struct _WPEBuffer WPEBuffer;

namespace WebKit {

class ScreencastController;
class ScreencastVNCServer;

// Process-wide entry point. Views register here; servers are configured
// with environment variables and started lazily:
//   WEBKIT_SCREENCAST_VNC=[host:]port
//   WEBKIT_SCREENCAST_VIEW_ONLY=1      (ignore remote input)
//   WEBKIT_SCREENCAST_VNC_PASSWORD=... (require VNC authentication)
//   WEBKIT_SCREENCAST_STATS=1          (log performance statistics periodically)
//   WEBKIT_SCREENCAST_MAX_FPS=N        (cap the updates per second sent to each client)
class ScreencastServerManager {
    friend NeverDestroyed<ScreencastServerManager>;
public:
    static ScreencastServerManager& singleton();

    void registerView(WPEView*);
    void unregisterView(WPEView*);

    // Damage hook, called by AcceleratedBackingStore right before a buffer is handed
    // to the platform for presentation (damage in buffer coordinates, empty = full).
    void willRenderBuffer(WPEView*, WPEBuffer*, std::span<const WebCore::IntRect> damage);

    // The view currently served to new clients (most recently registered).
    ScreencastController* activeController() const;

    bool isViewOnly() const { return m_viewOnly; }
    bool statsEnabled() const { return m_statsEnabled; }
    // Minimum time between the starts of two updates to the same client, if capped.
    std::optional<Seconds> minimumUpdateInterval() const { return m_minimumUpdateInterval; }

    // Null when VNC authentication is disabled.
    const UTF8CString& vncPassword() const { return m_vncPassword; }

private:
    ScreencastServerManager();
    ~ScreencastServerManager();

    void initializeIfNeeded();

    bool m_initialized { false };
    bool m_enabled { false };
    bool m_viewOnly { false };
    bool m_statsEnabled { false };
    std::optional<Seconds> m_minimumUpdateInterval;
    UTF8CString m_vncPassword;
    Vector<Ref<ScreencastController>> m_controllers;
    std::unique_ptr<ScreencastVNCServer> m_vncServer;
};

} // namespace WebKit
