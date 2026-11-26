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

#include <gio/gio.h>
#include <wtf/Expected.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/text/CString.h>
#include <wtf/text/WTFString.h>

namespace WebKit {

class RFBSession;
class ScreencastServerManager;

// Plain RFB (VNC) over TCP.
class ScreencastVNCServer {
    WTF_MAKE_TZONE_ALLOCATED(ScreencastVNCServer);
public:
    explicit ScreencastVNCServer(ScreencastServerManager&);
    ~ScreencastVNCServer();

    // address is "[host:]port"; host defaults to 127.0.0.1.
    bool start(const char* address);

private:
    void didAcceptConnection(GSocketConnection*);

    ScreencastServerManager& m_manager;
    GRefPtr<GSocketService> m_service;
    Vector<Ref<RFBSession>> m_sessions;
};

// Parses "port" (loopback), ":port" (all interfaces), "host:port" (numeric IPv4
// or localhost) or "[ipv6]:port" into a socket address.
Expected<GRefPtr<GSocketAddress>, String> screencastParseAddress(const char*);

} // namespace WebKit
