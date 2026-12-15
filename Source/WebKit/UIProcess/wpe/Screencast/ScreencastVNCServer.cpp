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
#include "ScreencastVNCServer.h"

#include "RFBSession.h"
#include "RFBTCPTransport.h"
#include "ScreencastController.h"
#include "ScreencastServerManager.h"
#include <wtf/glib/GLibExtras.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringToIntegerConversion.h>
#include <wtf/text/WTFString.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ScreencastVNCServer);

std::expected<GRefPtr<GSocketAddress>, String> screencastParseAddress(const char* address)
{
    // Accepted: "port" (loopback), ":port" (all interfaces), "host:port" with a
    // numeric IPv4 host or localhost, and "[ipv6]:port".
    String value = String::fromUTF8(address).trim(isASCIIWhitespace<char16_t>);
    String host = "127.0.0.1"_s;
    String portString = value;
    if (value.startsWith('[')) {
        size_t closingBracket = value.find(']');
        if (closingBracket == notFound || closingBracket + 1 >= value.length() || value[closingBracket + 1] != ':')
            return makeUnexpected("expected [ipv6]:port"_s);
        host = value.substring(1, closingBracket - 1);
        portString = value.substring(closingBracket + 2);
    } else if (size_t separator = value.find(':'); separator != notFound) {
        if (value.find(':', separator + 1) != notFound)
            return makeUnexpected("IPv6 addresses must be written as [ipv6]:port"_s);
        host = value.left(separator);
        portString = value.substring(separator + 1);
        if (host.isEmpty())
            host = "0.0.0.0"_s;
        else if (host == "localhost"_s)
            host = "127.0.0.1"_s;
    }

    auto port = parseInteger<uint16_t>(portString);
    if (!port)
        return makeUnexpected(makeString("invalid port '"_s, portString, "'"_s));

    GRefPtr<GSocketAddress> socketAddress = adoptGRef(g_inet_socket_address_new_from_string(makeUTF8CString(host).legacyCStringPointer(), *port));
    if (!socketAddress)
        return makeUnexpected(makeString("invalid host '"_s, host, "' (a numeric address or localhost is expected)"_s));
    return socketAddress;
}

ScreencastVNCServer::ScreencastVNCServer(ScreencastServerManager& manager)
    : m_manager(manager)
{
}

ScreencastVNCServer::~ScreencastVNCServer()
{
    if (m_service) {
        g_signal_handlers_disconnect_by_data(m_service.get(), this);
        g_socket_service_stop(m_service.get());
        g_socket_listener_close(G_SOCKET_LISTENER(m_service.get()));
    }

    for (auto& session : std::exchange(m_sessions, { }))
        session->close();
}

bool ScreencastVNCServer::start(const char* address)
{
    auto parsedAddress = screencastParseAddress(address);
    if (!parsedAddress) {
        SAFE_G_WARNING("Screencast/VNC: invalid address '%s': %s", address, makeUTF8CString(parsedAddress.error()));
        return false;
    }
    auto socketAddress = WTF::move(*parsedAddress);

    m_service = adoptGRef(g_socket_service_new());
    GUniqueOutPtr<GError> error;
    GRefPtr<GSocketAddress> effectiveAddress;
    if (!g_socket_listener_add_address(G_SOCKET_LISTENER(m_service.get()), socketAddress.get(), G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, nullptr, &effectiveAddress.outPtr(), &error.outPtr())) {
        g_warning("Screencast/VNC: failed to listen on '%s': %s", address, error->message);
        m_service = nullptr;
        return false;
    }

    g_signal_connect(m_service.get(), "incoming", G_CALLBACK(+[](GSocketService*, GSocketConnection* connection, GObject*, gpointer userData) -> gboolean {
        static_cast<ScreencastVNCServer*>(userData)->didAcceptConnection(connection);
        return TRUE;
    }), this);
    g_socket_service_start(m_service.get());

    GUniquePtr<char> addressString(g_socket_connectable_to_string(G_SOCKET_CONNECTABLE(effectiveAddress.get())));
    g_message("Screencast: VNC server listening on %s", addressString.get());
    return true;
}

void ScreencastVNCServer::didAcceptConnection(GSocketConnection* connection)
{
    auto* controller = m_manager.activeController();
    if (!controller) {
        g_warning("Screencast/VNC: rejecting connection, there's no view to serve");
        g_io_stream_close(G_IO_STREAM(connection), nullptr, nullptr);
        return;
    }

    Ref transport = RFBTCPTransport::create(GRefPtr<GSocketConnection> { connection });
    Ref session = RFBSession::create(transport.copyRef(), *controller, [this](RFBSession& session) {
        m_sessions.removeFirstMatching([&session](auto& item) {
            return item.ptr() == &session;
        });
        g_message("Screencast/VNC: client disconnected (%zu remaining)", m_sessions.size());
    });
    m_sessions.append(session.copyRef());
    g_message("Screencast/VNC: client connected (%zu total)", m_sessions.size());
    transport->start();
    session->start();
}

} // namespace WebKit
