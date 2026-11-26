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
#include "ScreencastInputInjector.h"

#include "ScreencastController.h"
#include <array>
#include <wpe/wpe-platform.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/glib/GUniquePtr.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(ScreencastInputInjector);

// X11 keysyms (== WPE keyvals) for modifier keys.
static constexpr uint32_t keysymShiftL = 0xffe1;
static constexpr uint32_t keysymShiftR = 0xffe2;
static constexpr uint32_t keysymControlL = 0xffe3;
static constexpr uint32_t keysymControlR = 0xffe4;
static constexpr uint32_t keysymMetaL = 0xffe7;
static constexpr uint32_t keysymMetaR = 0xffe8;
static constexpr uint32_t keysymAltL = 0xffe9;
static constexpr uint32_t keysymAltR = 0xffea;
static constexpr uint32_t keysymSuperL = 0xffeb;
static constexpr uint32_t keysymSuperR = 0xffec;

struct ButtonMapping {
    uint8_t maskBit;
    guint button;
    unsigned modifier;
};

static constexpr std::array<ButtonMapping, 3> buttonMappings { {
    { 1 << 0, WPE_BUTTON_PRIMARY, WPE_MODIFIER_POINTER_BUTTON1 },
    { 1 << 1, WPE_BUTTON_MIDDLE, WPE_MODIFIER_POINTER_BUTTON2 },
    { 1 << 2, WPE_BUTTON_SECONDARY, WPE_MODIFIER_POINTER_BUTTON3 },
} };

static guint32 currentEventTime()
{
    return static_cast<guint32>(g_get_monotonic_time() / 1000);
}

// Takes ownership of the (boxed) event.
static void dispatchEvent(WPEView* view, WPEEvent* event)
{
    wpe_view_event(view, event);
    wpe_event_unref(event);
}

ScreencastInputInjector::ScreencastInputInjector(ScreencastController& controller)
    : m_controller(controller)
{
}

ScreencastInputInjector::~ScreencastInputInjector()
{
    releaseAll();
}

unsigned ScreencastInputInjector::keyboardModifiers() const
{
    return m_keyboardModifiers;
}

unsigned ScreencastInputInjector::pointerModifiers() const
{
    unsigned modifiers = 0;
    for (const auto& mapping : buttonMappings) {
        if (m_buttonMask & mapping.maskBit)
            modifiers |= mapping.modifier;
    }
    return modifiers;
}

void ScreencastInputInjector::handlePointerEvent(uint8_t buttonMask, unsigned x, unsigned y)
{
    RefPtr controller = m_controller.get();
    if (!controller || !controller->view())
        return;

    auto* view = controller->view();

    // Framebuffer (device pixels) to view (logical) coordinates.
    auto frameSize = controller->frameSize();
    int viewWidth = wpe_view_get_width(view);
    int viewHeight = wpe_view_get_height(view);
    double newX = frameSize.width() > 0 ? static_cast<double>(x) * viewWidth / frameSize.width() : x;
    double newY = frameSize.height() > 0 ? static_cast<double>(y) * viewHeight / frameSize.height() : y;

    if (newX != m_x || newY != m_y) {
        double deltaX = newX - m_x;
        double deltaY = newY - m_y;
        m_x = newX;
        m_y = newY;
        dispatchEvent(view, wpe_event_pointer_move_new(WPE_EVENT_POINTER_MOVE, view, WPE_INPUT_SOURCE_MOUSE, currentEventTime(),
            static_cast<WPEModifiers>(keyboardModifiers() | pointerModifiers()), m_x, m_y, deltaX, deltaY));
    }

    for (const auto& mapping : buttonMappings) {
        bool wasPressed = m_buttonMask & mapping.maskBit;
        bool isPressed = buttonMask & mapping.maskBit;
        if (wasPressed == isPressed)
            continue;

        auto time = currentEventTime();
        if (isPressed) {
            m_buttonMask |= mapping.maskBit;
            auto pressCount = wpe_view_compute_press_count(view, m_x, m_y, mapping.button, time);
            dispatchEvent(view, wpe_event_pointer_button_new(WPE_EVENT_POINTER_DOWN, view, WPE_INPUT_SOURCE_MOUSE, time,
                static_cast<WPEModifiers>(keyboardModifiers() | pointerModifiers()), mapping.button, m_x, m_y, pressCount));
        } else {
            // Like the WPE Wayland backend, the released button is no longer part of the
            // modifiers of its release event (WebKit derives the pressed buttons from them).
            m_buttonMask &= ~mapping.maskBit;
            dispatchEvent(view, wpe_event_pointer_button_new(WPE_EVENT_POINTER_UP, view, WPE_INPUT_SOURCE_MOUSE, time,
                static_cast<WPEModifiers>(keyboardModifiers() | pointerModifiers()), mapping.button, m_x, m_y, 0));
        }
    }

    // Wheel "buttons" are reported as press+release pairs; act on the press.
    // Scroll values follow the WPE Wayland backend: positive means up / left.
    uint8_t newWheelBits = buttonMask & ~m_buttonMask & 0x78;
    if (newWheelBits & (1 << 3))
        dispatchScroll(0, 1);
    if (newWheelBits & (1 << 4))
        dispatchScroll(0, -1);
    if (newWheelBits & (1 << 5))
        dispatchScroll(1, 0);
    if (newWheelBits & (1 << 6))
        dispatchScroll(-1, 0);
    m_buttonMask = (m_buttonMask & 0x07) | (buttonMask & 0x78);
}

void ScreencastInputInjector::dispatchScroll(double deltaX, double deltaY)
{
    RefPtr controller = m_controller.get();
    if (!controller || !controller->view())
        return;

    auto* view = controller->view();
    dispatchEvent(view, wpe_event_scroll_new(view, WPE_INPUT_SOURCE_MOUSE, currentEventTime(),
        static_cast<WPEModifiers>(keyboardModifiers() | pointerModifiers()), deltaX, deltaY, FALSE, FALSE, m_x, m_y));
}

void ScreencastInputInjector::updateKeyboardModifier(uint32_t keysym, bool pressed)
{
    unsigned modifier = 0;
    switch (keysym) {
    case keysymShiftL:
    case keysymShiftR:
        modifier = WPE_MODIFIER_KEYBOARD_SHIFT;
        break;
    case keysymControlL:
    case keysymControlR:
        modifier = WPE_MODIFIER_KEYBOARD_CONTROL;
        break;
    case keysymAltL:
    case keysymAltR:
        modifier = WPE_MODIFIER_KEYBOARD_ALT;
        break;
    case keysymMetaL:
    case keysymMetaR:
    case keysymSuperL:
    case keysymSuperR:
        modifier = WPE_MODIFIER_KEYBOARD_META;
        break;
    default:
        return;
    }

    if (pressed)
        m_keyboardModifiers |= modifier;
    else
        m_keyboardModifiers &= ~modifier;
}

static guint keycodeForKeysym(WPEView* view, uint32_t keysym)
{
    auto* keymap = wpe_display_get_keymap(wpe_view_get_display(view));
    if (!keymap)
        return 0;

    WPEKeymapEntry* entries = nullptr;
    guint entriesCount = 0;
    guint keycode = 0;
    if (wpe_keymap_get_entries_for_keyval(keymap, keysym, &entries, &entriesCount) && entriesCount)
        keycode = entries->keycode;
    g_free(entries);
    return keycode;
}

void ScreencastInputInjector::handleKeyEvent(bool pressed, uint32_t keysym)
{
    RefPtr controller = m_controller.get();
    if (!controller || !controller->view() || !keysym)
        return;

    auto* view = controller->view();
    guint keycode = keycodeForKeysym(view, keysym);

    if (!pressed) {
        // Clients may report a different keysym on release than on press for the
        // same physical key (e.g. 'A' pressed with Shift, 'a' released after Shift
        // was released), so fall back to matching by keycode. Releasing a key that
        // wasn't pressed through this client is ignored.
        size_t index = m_pressedKeys.findIf([&](auto& key) {
            return key.keysym == keysym;
        });
        if (index == notFound && keycode) {
            index = m_pressedKeys.findIf([&](auto& key) {
                return key.keycode == keycode;
            });
        }
        if (index == notFound)
            return;

        auto key = m_pressedKeys[index];
        m_pressedKeys.removeAt(index);
        keysym = key.keysym;
        keycode = key.keycode;
    } else {
        bool alreadyPressed = m_pressedKeys.containsIf([&](auto& key) {
            return key.keysym == keysym;
        });
        if (!alreadyPressed)
            m_pressedKeys.append({ keysym, keycode });
    }

    // Modifiers of a modifier key event reflect the state *before* the event.
    auto modifiers = keyboardModifiers() | pointerModifiers();
    updateKeyboardModifier(keysym, pressed);

    dispatchEvent(view, wpe_event_keyboard_new(pressed ? WPE_EVENT_KEYBOARD_KEY_DOWN : WPE_EVENT_KEYBOARD_KEY_UP, view, WPE_INPUT_SOURCE_KEYBOARD, currentEventTime(),
        static_cast<WPEModifiers>(modifiers), keycode, keysym));
}

void ScreencastInputInjector::releaseAll()
{
    while (!m_pressedKeys.isEmpty()) {
        auto keysym = m_pressedKeys.last().keysym;
        handleKeyEvent(false, keysym);
        // The view may be gone already, in which case nothing gets released.
        if (!m_pressedKeys.isEmpty() && m_pressedKeys.last().keysym == keysym)
            m_pressedKeys.removeLast();
    }
    m_pressedKeys.clear();
    m_keyboardModifiers = 0;

    RefPtr controller = m_controller.get();
    if (controller && controller->view()) {
        auto* view = controller->view();
        for (const auto& mapping : buttonMappings) {
            if (!(m_buttonMask & mapping.maskBit))
                continue;
            m_buttonMask &= ~mapping.maskBit;
            dispatchEvent(view, wpe_event_pointer_button_new(WPE_EVENT_POINTER_UP, view, WPE_INPUT_SOURCE_MOUSE, currentEventTime(),
                static_cast<WPEModifiers>(pointerModifiers()), mapping.button, m_x, m_y, 0));
        }
    }
    m_buttonMask = 0;
}

} // namespace WebKit
