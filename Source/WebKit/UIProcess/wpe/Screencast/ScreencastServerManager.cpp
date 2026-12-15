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
#include "ScreencastServerManager.h"

#include "ScreencastController.h"
#include "ScreencastVNCServer.h"
#include <cmath>
#include <glib.h>

namespace WebKit {

ScreencastServerManager& ScreencastServerManager::singleton()
{
    static NeverDestroyed<ScreencastServerManager> manager;
    return manager;
}

ScreencastServerManager::ScreencastServerManager() = default;

ScreencastServerManager::~ScreencastServerManager() = default;

void ScreencastServerManager::initializeIfNeeded()
{
    if (m_initialized)
        return;
    m_initialized = true;

    if (const char* viewOnly = g_getenv("WEBKIT_SCREENCAST_VIEW_ONLY"))
        m_viewOnly = *viewOnly && g_strcmp0(viewOnly, "0");

    if (const char* stats = g_getenv("WEBKIT_SCREENCAST_STATS"))
        m_statsEnabled = *stats && g_strcmp0(stats, "0");

    if (const char* maxFPS = g_getenv("WEBKIT_SCREENCAST_MAX_FPS"); maxFPS && *maxFPS) {
        char* end = nullptr;
        double fps = g_ascii_strtod(maxFPS, &end);
        if (end && !*end && fps > 0 && std::isfinite(fps))
            m_minimumUpdateInterval = Seconds(1 / fps);
        else if (!(end && !*end && !fps))
            g_warning("Screencast: ignoring invalid WEBKIT_SCREENCAST_MAX_FPS '%s'", maxFPS);
    }

    if (const char* password = g_getenv("WEBKIT_SCREENCAST_VNC_PASSWORD"); password && *password) {
        m_vncPassword = UTF8CString::unsafeFromUTF8(password);
        if (m_vncPassword.length() > 8)
            g_warning("Screencast/VNC: only the first 8 characters of the password are used by VNC authentication");
    }

    if (const char* vncAddress = g_getenv("WEBKIT_SCREENCAST_VNC"); vncAddress && *vncAddress) {
        auto server = makeUnique<ScreencastVNCServer>(*this);
        if (server->start(vncAddress)) {
            m_vncServer = WTF::move(server);
            g_message("Screencast: VNC authentication is %s", m_vncPassword.isNull() ? "disabled" : "enabled");
            if (m_minimumUpdateInterval)
                g_message("Screencast: updates capped to %.1f per second per client", 1 / m_minimumUpdateInterval->seconds());
        }
    }

    m_enabled = !!m_vncServer;
}

void ScreencastServerManager::registerView(WPEView* view)
{
    initializeIfNeeded();
    if (!m_enabled)
        return;

    m_controllers.append(ScreencastController::create(view));
}

void ScreencastServerManager::unregisterView(WPEView* view)
{
    if (!m_enabled)
        return;

    size_t index = m_controllers.findIf([view](auto& controller) {
        return controller->view() == view;
    });
    if (index == notFound)
        return;

    Ref controller = m_controllers[index];
    m_controllers.removeAt(index);
    controller->invalidate();
}

void ScreencastServerManager::willRenderBuffer(WPEView* view, WPEBuffer* buffer, std::span<const WebCore::IntRect> damage)
{
    if (!m_enabled)
        return;

    for (auto& controller : m_controllers) {
        if (controller->view() == view) {
            controller->willRenderBuffer(buffer, damage);
            return;
        }
    }
}

ScreencastController* ScreencastServerManager::activeController() const
{
    return m_controllers.isEmpty() ? nullptr : m_controllers.last().ptr();
}

} // namespace WebKit
