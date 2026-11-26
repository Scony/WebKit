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
#include "RFBTCPTransport.h"

#include <array>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <wtf/RunLoop.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RFBTCPTransport);

static constexpr size_t readChunkSize = 4096;

Ref<RFBTCPTransport> RFBTCPTransport::create(GRefPtr<GSocketConnection>&& connection)
{
    return adoptRef(*new RFBTCPTransport(WTF::move(connection)));
}

RFBTCPTransport::RFBTCPTransport(GRefPtr<GSocketConnection>&& connection)
    : m_connection(WTF::move(connection))
{
}

RFBTCPTransport::~RFBTCPTransport()
{
    close();
}

GSocket* RFBTCPTransport::socket() const
{
    return g_socket_connection_get_socket(m_connection.get());
}

void RFBTCPTransport::start()
{
    g_socket_set_blocking(socket(), FALSE);
    g_socket_set_option(socket(), IPPROTO_TCP, TCP_NODELAY, 1, nullptr);
    m_readMonitor.start(socket(), G_IO_IN, RunLoop::currentSingleton(), nullptr, [this, protectedThis = Ref { *this }](GIOCondition condition) -> gboolean {
        if (isClosed())
            return G_SOURCE_REMOVE;

        if (condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
            // Process any remaining data before closing.
            if (condition & G_IO_IN)
                read();
            didClose();
            return G_SOURCE_REMOVE;
        }

        return read();
    });
}

gboolean RFBTCPTransport::read()
{
    std::array<uint8_t, readChunkSize> buffer;
    while (!isClosed()) {
        GUniqueOutPtr<GError> error;
        auto bytesRead = g_socket_receive(socket(), reinterpret_cast<char*>(buffer.data()), buffer.size(), nullptr, &error.outPtr());
        if (bytesRead < 0) {
            if (g_error_matches(error.get(), G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
                return G_SOURCE_CONTINUE;
            didClose();
            return G_SOURCE_REMOVE;
        }

        if (!bytesRead) {
            didClose();
            return G_SOURCE_REMOVE;
        }

        if (RefPtr client = m_client.get())
            client->transportDidReceiveData(std::span<const uint8_t> { buffer }.first(bytesRead));
    }
    return G_SOURCE_REMOVE;
}

void RFBTCPTransport::send(Vector<uint8_t>&& data)
{
    if (isClosed() || data.isEmpty())
        return;

    bool wasEmpty = m_outgoing.isEmpty();
    m_outgoing.append(WTF::move(data));
    if (wasEmpty)
        write(false);
}

void RFBTCPTransport::write(bool notifyWhenDrained)
{
    while (!isClosed() && !m_outgoing.isEmpty()) {
        auto pending = m_outgoing.first().span().subspan(m_outgoingOffset);
        GUniqueOutPtr<GError> error;
        auto bytesWritten = g_socket_send(socket(), reinterpret_cast<const char*>(pending.data()), pending.size(), nullptr, &error.outPtr());
        if (bytesWritten < 0) {
            if (g_error_matches(error.get(), G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) {
                waitForWritability();
                return;
            }
            didClose();
            return;
        }

        m_outgoingOffset += bytesWritten;
        if (m_outgoingOffset == m_outgoing.first().size()) {
            m_outgoing.removeFirst();
            m_outgoingOffset = 0;
        }
    }

    if (isClosed() || !notifyWhenDrained)
        return;

    // Only notify when output was previously blocked; a synchronous send()
    // that completes immediately doesn't re-enter the client.
    if (RefPtr client = m_client.get())
        client->transportDidDrainOutput();
}

void RFBTCPTransport::waitForWritability()
{
    if (m_writeMonitor.isActive())
        return;

    m_writeMonitor.start(socket(), G_IO_OUT, RunLoop::currentSingleton(), nullptr, [this, protectedThis = Ref { *this }](GIOCondition condition) -> gboolean {
        // The monitor can't be stopped from within its own callback.
        RunLoop::currentSingleton().dispatch([this, protectedThis, condition] {
            m_writeMonitor.stop();
            if (condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
                didClose();
                return;
            }
            write(true);
        });
        return G_SOURCE_REMOVE;
    });
}

void RFBTCPTransport::close()
{
    if (isClosed())
        return;

    m_readMonitor.stop();
    m_writeMonitor.stop();
    m_outgoing.clear();
    m_outgoingOffset = 0;
    g_io_stream_close(G_IO_STREAM(m_connection.get()), nullptr, nullptr);
    m_connection = nullptr;
}

void RFBTCPTransport::didClose()
{
    if (isClosed())
        return;

    close();
    if (RefPtr client = m_client.get())
        client->transportDidClose();
}

} // namespace WebKit
