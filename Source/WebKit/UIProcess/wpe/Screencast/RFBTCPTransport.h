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

#include "RFBTransport.h"
#include <gio/gio.h>
#include <wtf/Deque.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/glib/GSocketMonitor.h>

namespace WebKit {

class RFBTCPTransport final : public RFBTransport {
    WTF_MAKE_TZONE_ALLOCATED(RFBTCPTransport);
public:
    static Ref<RFBTCPTransport> create(GRefPtr<GSocketConnection>&&);
    ~RFBTCPTransport();

    void start();

    void send(Vector<uint8_t>&&) final;
    bool hasPendingOutput() const final { return !m_outgoing.isEmpty(); }
    void close() final;

private:
    explicit RFBTCPTransport(GRefPtr<GSocketConnection>&&);

    GSocket* socket() const;
    bool isClosed() const { return !m_connection; }
    gboolean read();
    void write(bool notifyWhenDrained);
    void waitForWritability();
    void didClose();

    GRefPtr<GSocketConnection> m_connection;
    GSocketMonitor m_readMonitor;
    GSocketMonitor m_writeMonitor;
    Deque<Vector<uint8_t>> m_outgoing;
    size_t m_outgoingOffset { 0 };
};

} // namespace WebKit
