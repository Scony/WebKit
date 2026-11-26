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

#include <wtf/TZoneMalloc.h>
#include <wtf/Vector.h>
#include <wtf/WeakPtr.h>

namespace WebKit {

class ScreencastController;

// Translates remote input (in framebuffer pixel coordinates, X11 keysyms) into
// WPEEvents injected into the view with wpe_view_event(), i.e. the same path
// as real input. Holds the per-client input state (pressed buttons/keys).
class ScreencastInputInjector {
    WTF_MAKE_TZONE_ALLOCATED(ScreencastInputInjector);
public:
    explicit ScreencastInputInjector(ScreencastController&);
    ~ScreencastInputInjector();

    // RFB semantics: mask bit 0 = left, 1 = middle, 2 = right, 3/4 = wheel up/down, 5/6 = wheel left/right.
    void handlePointerEvent(uint8_t buttonMask, unsigned x, unsigned y);
    void handleKeyEvent(bool pressed, uint32_t keysym);

    // Releases everything still pressed (e.g. when the client disconnects).
    void releaseAll();

private:
    unsigned keyboardModifiers() const;
    unsigned pointerModifiers() const;
    void updateKeyboardModifier(uint32_t keysym, bool pressed);
    void dispatchScroll(double deltaX, double deltaY);

    WeakPtr<ScreencastController> m_controller;
    uint8_t m_buttonMask { 0 };
    double m_x { 0 };
    double m_y { 0 };
    unsigned m_keyboardModifiers { 0 };
    struct PressedKey {
        uint32_t keysym { 0 };
        unsigned keycode { 0 };
    };
    Vector<PressedKey> m_pressedKeys;
};

} // namespace WebKit
