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
#include "RFBSession.h"

#include "ScreencastServerManager.h"
#include <glib.h>
#include <wtf/ASCIICType.h>
#include <wtf/CryptographicUtilities.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/StdLibExtras.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/ASCIILiteral.h>

#if USE(GCRYPT)
#include <gcrypt.h>
#include <pal/crypto/gcrypt/Handle.h>
#include <pal/crypto/gcrypt/Initialization.h>
#elif USE(OPENSSL)
#include <openssl/evp.h>
#include <openssl/provider.h>
#endif

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RFBSession);

namespace RFB {

enum class ClientMessage : uint8_t {
    SetPixelFormat = 0,
    SetEncodings = 2,
    FramebufferUpdateRequest = 3,
    KeyEvent = 4,
    PointerEvent = 5,
    ClientCutText = 6,
};

enum class ServerMessage : uint8_t {
    FramebufferUpdate = 0,
};

static constexpr uint8_t securityTypeNone = 1;
static constexpr uint8_t securityTypeVNCAuthentication = 2;
static constexpr int32_t encodingRaw = 0;
static constexpr int32_t encodingZlib = 6;
static constexpr int32_t encodingTight = 7;
static constexpr int32_t encodingZRLE = 16;
static constexpr int32_t pseudoEncodingQualityLevel0 = -32;
static constexpr int32_t pseudoEncodingQualityLevel9 = -23;
static constexpr int32_t pseudoEncodingCompressionLevel0 = -256;
static constexpr int32_t pseudoEncodingCompressionLevel9 = -247;
static constexpr int32_t pseudoEncodingDesktopSize = -223;
static constexpr size_t maxClientCutTextLength = 1024 * 1024;
static constexpr auto desktopName = "WPE WebKit"_s;

} // namespace RFB

static void appendU8(Vector<uint8_t>& buffer, uint8_t value)
{
    buffer.append(value);
}

static void appendU16(Vector<uint8_t>& buffer, uint16_t value)
{
    buffer.append(static_cast<uint8_t>(value >> 8));
    buffer.append(static_cast<uint8_t>(value));
}

static void appendU32(Vector<uint8_t>& buffer, uint32_t value)
{
    buffer.append(static_cast<uint8_t>(value >> 24));
    buffer.append(static_cast<uint8_t>(value >> 16));
    buffer.append(static_cast<uint8_t>(value >> 8));
    buffer.append(static_cast<uint8_t>(value));
}

static uint16_t readU16(std::span<const uint8_t> data, size_t offset)
{
    return (static_cast<uint16_t>(data[offset]) << 8) | data[offset + 1];
}

static uint32_t readU32(std::span<const uint8_t> data, size_t offset)
{
    return (static_cast<uint32_t>(data[offset]) << 24) | (static_cast<uint32_t>(data[offset + 1]) << 16) | (static_cast<uint32_t>(data[offset + 2]) << 8) | data[offset + 3];
}

static void appendRectangleHeader(Vector<uint8_t>& buffer, uint16_t x, uint16_t y, uint16_t width, uint16_t height, int32_t encoding)
{
    appendU16(buffer, x);
    appendU16(buffer, y);
    appendU16(buffer, width);
    appendU16(buffer, height);
    appendU32(buffer, static_cast<uint32_t>(encoding));
}

#if USE(GCRYPT)
static std::optional<std::array<uint8_t, 16>> desEncrypt(std::span<const uint8_t, 8> key, std::span<const uint8_t, 16> input)
{
    // The UI process doesn't initialize libgcrypt by itself.
    if (!gcry_control(GCRYCTL_INITIALIZATION_FINISHED_P))
        PAL::GCrypt::initialize();

    PAL::GCrypt::Handle<gcry_cipher_hd_t> handle;
    if (gcry_cipher_open(&handle, GCRY_CIPHER_DES, GCRY_CIPHER_MODE_ECB, 0))
        return std::nullopt;
    // Passwords may well map to "weak" DES keys; VNC doesn't care.
    gcry_cipher_ctl(handle, GCRYCTL_SET_ALLOW_WEAK_KEY, nullptr, 1);
    if (gcry_cipher_setkey(handle, key.data(), key.size()))
        return std::nullopt;

    std::array<uint8_t, 16> output;
    if (gcry_cipher_encrypt(handle, output.data(), output.size(), input.data(), input.size()))
        return std::nullopt;
    return output;
}
#elif USE(OPENSSL)
static std::optional<std::array<uint8_t, 16>> desEncrypt(std::span<const uint8_t, 8> key, std::span<const uint8_t, 16> input)
{
    // OpenSSL 3 only provides single DES through its legacy provider. Load it into a
    // private library context so that the process-wide OpenSSL setup is left untouched.
    static OSSL_LIB_CTX* libraryContext = [] {
        auto* context = OSSL_LIB_CTX_new();
        if (context && !OSSL_PROVIDER_load(context, "legacy")) {
            OSSL_LIB_CTX_free(context);
            context = nullptr;
        }
        return context;
    }();
    if (!libraryContext)
        return std::nullopt;

    std::unique_ptr<EVP_CIPHER, decltype(&EVP_CIPHER_free)> cipher(EVP_CIPHER_fetch(libraryContext, "DES-ECB", nullptr), EVP_CIPHER_free);
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!cipher || !context)
        return std::nullopt;
    if (EVP_EncryptInit_ex2(context.get(), cipher.get(), key.data(), nullptr, nullptr) != 1)
        return std::nullopt;
    EVP_CIPHER_CTX_set_padding(context.get(), 0);

    std::array<uint8_t, 16> output;
    int length = 0;
    if (EVP_EncryptUpdate(context.get(), output.data(), &length, input.data(), input.size()) != 1 || length != static_cast<int>(output.size()))
        return std::nullopt;
    return output;
}
#endif

// VNC Authentication (RFC 6143, 7.2.2): the response is the challenge encrypted with
// DES, keyed with the first 8 password characters, each with its bits reversed.
static std::optional<std::array<uint8_t, 16>> vncAuthenticationResponse(const UTF8CString& password, std::span<const uint8_t, 16> challenge)
{
    std::array<uint8_t, 8> key { };
    auto passwordBytes = password.span();
    for (size_t i = 0; i < std::min(key.size(), passwordBytes.size()); ++i) {
        uint8_t c = passwordBytes[i];
        uint8_t reversed = 0;
        for (unsigned bit = 0; bit < 8; ++bit) {
            if (c & (1 << bit))
                reversed |= 1 << (7 - bit);
        }
        key[i] = reversed;
    }
#if USE(GCRYPT) || USE(OPENSSL)
    return desEncrypt(key, challenge);
#else
    UNUSED_PARAM(challenge);
    return std::nullopt;
#endif
}

Ref<RFBSession> RFBSession::create(Ref<RFBTransport>&& transport, ScreencastController& controller, Function<void(RFBSession&)>&& closeHandler)
{
    return adoptRef(*new RFBSession(WTF::move(transport), controller, WTF::move(closeHandler)));
}

RFBSession::RFBSession(Ref<RFBTransport>&& transport, ScreencastController& controller, Function<void(RFBSession&)>&& closeHandler)
    : m_transport(WTF::move(transport))
    , m_controller(controller)
    , m_closeHandler(WTF::move(closeHandler))
    , m_encodingContext(EncodingContext::create(*this))
{
    m_transport->setClient(*this);
    setPixelFormat({ });
    m_password = ScreencastServerManager::singleton().vncPassword();
    m_securityType = m_password.isNull() ? RFB::securityTypeNone : RFB::securityTypeVNCAuthentication;
    if (!ScreencastServerManager::singleton().isViewOnly())
        m_inputInjector = makeUnique<ScreencastInputInjector>(controller);
}

RFBSession::~RFBSession()
{
    m_encodingContext->session = nullptr;
    if (RefPtr controller = m_controller)
        controller->removeObserver(*this);
}

void RFBSession::start()
{
    static constexpr auto serverVersion = "RFB 003.008\n"_s;
    m_transport->send(Vector<uint8_t> { serverVersion.span8() });
}

void RFBSession::close()
{
    if (m_state == State::Closed)
        return;

    Ref protectedThis { *this };
    m_state = State::Closed;
    m_input.clear();
    m_statsTimer = nullptr;
    m_updateRateTimer = nullptr;
    if (m_inputInjector)
        m_inputInjector->releaseAll();
    if (RefPtr controller = m_controller)
        controller->removeObserver(*this);
    m_transport->close();
    if (auto closeHandler = std::exchange(m_closeHandler, nullptr))
        closeHandler(*this);
}

void RFBSession::transportDidReceiveData(std::span<const uint8_t> data)
{
    if (m_state == State::Closed)
        return;

    Ref protectedThis { *this };
    // Client messages are small; only ClientCutText can be up to 1 MiB. Input
    // processing pauses at times (waiting for the first frame or for an
    // encoding to finish), so don't let a client make the buffer grow forever.
    static constexpr size_t maxInputBufferSize = RFB::maxClientCutTextLength + 64 * 1024;
    if (m_input.size() + data.size() > maxInputBufferSize) {
        g_warning("Screencast/VNC: too much pending client input, closing the connection");
        close();
        return;
    }
    m_input.append(data);
    processInput();
}

void RFBSession::processInput()
{
    size_t offset = 0;
    while (offset < m_input.size() && m_state != State::Closed) {
        auto pending = m_input.span().subspan(offset);
        size_t consumed = 0;
        switch (m_state) {
        case State::ProtocolVersion:
            consumed = processProtocolVersion(pending);
            break;
        case State::SecurityType:
            consumed = processSecurityType(pending);
            break;
        case State::VNCAuthResponse:
            consumed = processVNCAuthResponse(pending);
            break;
        case State::ClientInit:
            consumed = processClientInit(pending);
            break;
        case State::WaitingForFirstFrame:
            // Client messages are kept until ServerInit has been sent.
            break;
        case State::Normal:
            consumed = processClientMessage(pending);
            break;
        case State::Closed:
            break;
        }
        if (!consumed)
            break;
        offset += consumed;
    }

    if (m_state == State::Closed)
        return;

    if (offset)
        m_input.removeAt(0, offset);
}

void RFBSession::transportDidDrainOutput()
{
    Ref protectedThis { *this };
    if (m_outputBlockedSince)
        m_stats.outputBlockedTime += MonotonicTime::now() - *std::exchange(m_outputBlockedSince, std::nullopt);
    maybeSendFramebufferUpdate();
}

void RFBSession::transportDidClose()
{
    close();
}

void RFBSession::screencastFrameAvailable()
{
    Ref protectedThis { *this };
    if (RefPtr controller = m_controller)
        m_dirtyRegion.unite(controller->lastFrameDamage());

    if (m_state == State::WaitingForFirstFrame) {
        sendServerInit();
        m_state = State::Normal;
        processInput();
    }
    maybeSendFramebufferUpdate();
}

void RFBSession::screencastControllerInvalidated()
{
    close();
}

size_t RFBSession::processProtocolVersion(std::span<const uint8_t> data)
{
    static constexpr size_t versionLength = 12;
    if (data.size() < versionLength)
        return 0;

    // "RFB xxx.yyy\n"
    if (data[0] != 'R' || data[1] != 'F' || data[2] != 'B' || data[3] != ' ' || data[7] != '.' || data[11] != '\n'
        || !isASCIIDigit(data[4]) || !isASCIIDigit(data[5]) || !isASCIIDigit(data[6]) || !isASCIIDigit(data[8]) || !isASCIIDigit(data[9]) || !isASCIIDigit(data[10])) {
        g_warning("Screencast/VNC: invalid protocol version message");
        close();
        return 0;
    }

    unsigned major = (data[4] - '0') * 100 + (data[5] - '0') * 10 + (data[6] - '0');
    unsigned minor = (data[8] - '0') * 100 + (data[9] - '0') * 10 + (data[10] - '0');
    if (major != 3) {
        g_warning("Screencast/VNC: unsupported protocol version %u.%u", major, minor);
        close();
        return 0;
    }

    m_protocolMinorVersion = minor >= 8 ? 8 : (minor == 7 ? 7 : 3);

    Vector<uint8_t> reply;
    if (m_protocolMinorVersion == 3) {
        // In 3.3 the server decides the security type and there's no SecurityResult for None.
        appendU32(reply, m_securityType);
        m_transport->send(WTF::move(reply));
        if (m_securityType == RFB::securityTypeVNCAuthentication)
            sendVNCAuthChallenge();
        else
            m_state = State::ClientInit;
    } else {
        appendU8(reply, 1);
        appendU8(reply, m_securityType);
        m_transport->send(WTF::move(reply));
        m_state = State::SecurityType;
    }
    return versionLength;
}

size_t RFBSession::processSecurityType(std::span<const uint8_t> data)
{
    if (data.empty())
        return 0;

    if (data[0] != m_securityType) {
        g_warning("Screencast/VNC: client requested unsupported security type %u", data[0]);
        if (m_protocolMinorVersion >= 8)
            sendSecurityResult(false, "Unsupported security type"_s);
        close();
        return 0;
    }

    if (m_securityType == RFB::securityTypeVNCAuthentication) {
        sendVNCAuthChallenge();
        return 1;
    }

    // In 3.7 there's no SecurityResult for None.
    if (m_protocolMinorVersion >= 8)
        sendSecurityResult(true);
    m_state = State::ClientInit;
    return 1;
}

void RFBSession::sendVNCAuthChallenge()
{
    cryptographicallyRandomValues(m_challenge);
    m_transport->send(Vector<uint8_t> { std::span<const uint8_t> { m_challenge } });
    m_state = State::VNCAuthResponse;
}

size_t RFBSession::processVNCAuthResponse(std::span<const uint8_t> data)
{
    static constexpr size_t responseLength = 16;
    if (data.size() < responseLength)
        return 0;

    auto expected = vncAuthenticationResponse(m_password, std::span<const uint8_t, 16> { m_challenge });
    bool succeeded = expected && !constantTimeMemcmp(std::span<const uint8_t> { *expected }, data.first(responseLength));
    // Never reuse a challenge.
    m_challenge.fill(0);
    sendSecurityResult(succeeded, "Authentication failed"_s);
    if (!succeeded) {
        g_warning("Screencast/VNC: client authentication failed");
        close();
        return 0;
    }

    m_state = State::ClientInit;
    return responseLength;
}

void RFBSession::sendSecurityResult(bool succeeded, ASCIILiteral failureReason)
{
    Vector<uint8_t> reply;
    appendU32(reply, succeeded ? 0 : 1);
    // The failure reason is only part of the protocol since 3.8.
    if (!succeeded && m_protocolMinorVersion >= 8) {
        appendU32(reply, failureReason.length());
        reply.append(failureReason.span8());
    }
    m_transport->send(WTF::move(reply));
}

size_t RFBSession::processClientInit(std::span<const uint8_t> data)
{
    if (data.empty())
        return 0;

    // The shared flag is ignored: all clients share the view.
    RefPtr controller = m_controller;
    if (!controller) {
        close();
        return 0;
    }

    controller->addObserver(*this);

    // The framebuffer size announced in ServerInit can't be changed later for
    // clients not supporting DesktopSize, so wait until the real size is known.
    if (!controller->hasFrame()) {
        m_state = State::WaitingForFirstFrame;
        return 1;
    }

    sendServerInit();
    m_state = State::Normal;
    return 1;
}

void RFBSession::sendServerInit()
{
    WebCore::IntSize size;
    if (RefPtr controller = m_controller)
        size = controller->frameSize();
    m_framebufferWidth = std::clamp(size.width(), 1, 0xffff);
    m_framebufferHeight = std::clamp(size.height(), 1, 0xffff);

    RFBPixelFormat native;
    Vector<uint8_t> message;
    appendU16(message, m_framebufferWidth);
    appendU16(message, m_framebufferHeight);
    appendU8(message, native.bitsPerPixel);
    appendU8(message, native.depth);
    appendU8(message, native.bigEndian);
    appendU8(message, native.trueColor);
    appendU16(message, native.redMax);
    appendU16(message, native.greenMax);
    appendU16(message, native.blueMax);
    appendU8(message, native.redShift);
    appendU8(message, native.greenShift);
    appendU8(message, native.blueShift);
    appendU8(message, 0);
    appendU8(message, 0);
    appendU8(message, 0);
    appendU32(message, RFB::desktopName.length());
    message.append(RFB::desktopName.span8());
    m_transport->send(WTF::move(message));

    if (ScreencastServerManager::singleton().statsEnabled() && !m_statsTimer) {
        m_statsStart = MonotonicTime::now();
        m_statsTimer = makeUnique<RunLoop::Timer>(Ref { RunLoop::currentSingleton() }, "RFBSession::StatsTimer"_s, [this] {
            logStats();
        });
        m_statsTimer->startRepeating(5_s);
    }
}

size_t RFBSession::processClientMessage(std::span<const uint8_t> data)
{
    switch (static_cast<RFB::ClientMessage>(data[0])) {
    case RFB::ClientMessage::SetPixelFormat: {
        static constexpr size_t length = 20;
        // An update being encoded uses the current format and encoding: wait
        // for it before changing them (this pauses reading client messages).
        if (data.size() < length || m_encodingInFlight)
            return 0;
        RFBPixelFormat format;
        format.bitsPerPixel = data[4];
        format.depth = data[5];
        format.bigEndian = data[6];
        format.trueColor = data[7];
        format.redMax = readU16(data, 8);
        format.greenMax = readU16(data, 10);
        format.blueMax = readU16(data, 12);
        format.redShift = data[14];
        format.greenShift = data[15];
        format.blueShift = data[16];
        setPixelFormat(format);
        return length;
    }
    case RFB::ClientMessage::SetEncodings: {
        if (data.size() < 4 || m_encodingInFlight)
            return 0;
        size_t count = readU16(data, 2);
        size_t length = 4 + count * 4;
        if (data.size() < length)
            return 0;
        setEncodings(data.subspan(4, count * 4));
        return length;
    }
    case RFB::ClientMessage::FramebufferUpdateRequest: {
        static constexpr size_t length = 10;
        if (data.size() < length)
            return 0;
        // The requested region is ignored for now: we always send the whole framebuffer.
        framebufferUpdateRequested(data[1]);
        return length;
    }
    case RFB::ClientMessage::KeyEvent: {
        static constexpr size_t length = 8;
        if (data.size() < length)
            return 0;
        if (m_inputInjector)
            m_inputInjector->handleKeyEvent(data[1], readU32(data, 4));
        return length;
    }
    case RFB::ClientMessage::PointerEvent: {
        static constexpr size_t length = 6;
        if (data.size() < length)
            return 0;
        if (m_inputInjector)
            m_inputInjector->handlePointerEvent(data[1], std::min<unsigned>(readU16(data, 2), m_framebufferWidth - 1), std::min<unsigned>(readU16(data, 4), m_framebufferHeight - 1));
        return length;
    }
    case RFB::ClientMessage::ClientCutText: {
        if (data.size() < 8)
            return 0;
        size_t textLength = readU32(data, 4);
        if (textLength > RFB::maxClientCutTextLength) {
            g_warning("Screencast/VNC: client cut text too long (%zu bytes)", textLength);
            close();
            return 0;
        }
        size_t length = 8 + textLength;
        if (data.size() < length)
            return 0;
        // Clipboard is not handled yet.
        return length;
    }
    }

    g_warning("Screencast/VNC: unknown client message type %u", data[0]);
    close();
    return 0;
}

void RFBSession::setPixelFormat(const RFBPixelFormat& format)
{
    if (!format.isValid()) {
        g_warning("Screencast/VNC: unsupported pixel format (%u bpp, true color %d)", format.bitsPerPixel, format.trueColor);
        close();
        return;
    }

    m_converter = RFBPixelConverter { format };
}

void RFBSession::setEncodings(std::span<const uint8_t> encodings)
{
    // Encodings come in the client's order of preference.
    std::optional<int32_t> preferredEncoding;
    std::optional<unsigned> qualityLevel;
    std::optional<unsigned> compressionLevel;
    m_supportsDesktopSize = false;
    for (size_t offset = 0; offset + 4 <= encodings.size(); offset += 4) {
        auto encoding = static_cast<int32_t>(readU32(encodings, offset));
        if (encoding == RFB::pseudoEncodingDesktopSize)
            m_supportsDesktopSize = true;
        else if (encoding >= RFB::pseudoEncodingQualityLevel0 && encoding <= RFB::pseudoEncodingQualityLevel9)
            qualityLevel = encoding - RFB::pseudoEncodingQualityLevel0;
        else if (encoding >= RFB::pseudoEncodingCompressionLevel0 && encoding <= RFB::pseudoEncodingCompressionLevel9)
            compressionLevel = encoding - RFB::pseudoEncodingCompressionLevel0;
        else if (!preferredEncoding && (encoding == RFB::encodingTight || encoding == RFB::encodingZRLE || encoding == RFB::encodingZlib || encoding == RFB::encodingRaw))
            preferredEncoding = encoding;
    }

    auto& context = m_encodingContext.get();
    switch (preferredEncoding.value_or(RFB::encodingRaw)) {
    case RFB::encodingTight:
        context.encoding = UpdateEncoding::Tight;
        if (!context.tightEncoder)
            context.tightEncoder = makeUnique<RFBTightEncoder>();
        context.tightEncoder->setQualityLevel(qualityLevel);
        if (compressionLevel)
            context.tightEncoder->setCompressionLevel(*compressionLevel);
        break;
    case RFB::encodingZRLE:
        context.encoding = UpdateEncoding::Zrle;
        if (!context.zrleEncoder)
            context.zrleEncoder = makeUnique<RFBZRLEEncoder>(RFBZRLEEncoder::Encoding::Zrle);
        if (compressionLevel)
            context.zrleEncoder->setCompressionLevel(*compressionLevel);
        break;
    case RFB::encodingZlib:
        context.encoding = UpdateEncoding::Zlib;
        if (!context.zlibEncoder)
            context.zlibEncoder = makeUnique<RFBZRLEEncoder>(RFBZRLEEncoder::Encoding::Zlib);
        if (compressionLevel)
            context.zlibEncoder->setCompressionLevel(*compressionLevel);
        break;
    default:
        context.encoding = UpdateEncoding::Raw;
        break;
    }
}

void RFBSession::framebufferUpdateRequested(bool incremental)
{
    m_updateRequested = true;
    if (!incremental)
        m_fullUpdateRequested = true;
    maybeSendFramebufferUpdate();
}

// Too many small rectangles cost more (headers, encoder setup) than they save.
static constexpr size_t maxUpdateRectangles = 32;

static Vector<WebCore::IntRect> updateRectangles(const WebCore::Region& region)
{
    auto rects = region.rects();
    if (rects.size() <= maxUpdateRectangles)
        return Vector<WebCore::IntRect> { rects.span() };
    return { region.bounds() };
}

// Everything an encoding job needs, owned by the job.
struct RFBSession::EncodingJob {
    ScreencastController::Framebuffer framebuffer;
    RFBPixelConverter converter;
    std::optional<WebCore::IntSize> desktopSize;
    // Rectangles inside the frame, sent with the session's encoding.
    Vector<WebCore::IntRect> rects;
    // Rectangles outside the frame (clients without DesktopSize), sent as Raw.
    Vector<WebCore::IntRect> paddingRects;
};

static void appendRawPixels(Vector<uint8_t>& buffer, const ScreencastController::Framebuffer& framebuffer, const WebCore::IntRect& rect, const RFBPixelConverter& converter)
{
    size_t bytesPerPixel = converter.bytesPerPixel();
    size_t rowLength = static_cast<size_t>(rect.width()) * bytesPerPixel;
    size_t offset = buffer.size();
    buffer.grow(offset + rowLength * rect.height());
    auto output = buffer.mutableSpan().subspan(offset);

    // Areas not covered by the frame are filled with black (all zero in any true color format).
    unsigned copyWidth = std::clamp<int>(static_cast<int>(framebuffer.width) - rect.x(), 0, rect.width());
    unsigned copyHeight = std::clamp<int>(static_cast<int>(framebuffer.height) - rect.y(), 0, rect.height());
    size_t copyLength = static_cast<size_t>(copyWidth) * bytesPerPixel;
    for (unsigned y = 0; y < static_cast<unsigned>(rect.height()); ++y) {
        auto destination = output.subspan(y * rowLength, rowLength);
        if (y >= copyHeight) {
            zeroSpan(destination);
            continue;
        }
        if (copyLength < rowLength)
            zeroSpan(destination.subspan(copyLength));
        if (copyWidth)
            converter.convertRow(destination.first(copyLength), framebuffer.row(rect.y() + y, rect.x(), copyWidth), copyWidth);
    }
}

std::pair<Vector<uint8_t>, unsigned> RFBSession::encodeFramebufferUpdate(EncodingContext& context, const EncodingJob& job)
{
    Vector<uint8_t> message;
    appendU8(message, static_cast<uint8_t>(RFB::ServerMessage::FramebufferUpdate));
    appendU8(message, 0);
    // Number of rectangles, patched below: Tight may split rectangles.
    appendU16(message, 0);
    unsigned rectangleCount = 0;
    if (job.desktopSize) {
        appendRectangleHeader(message, 0, 0, job.desktopSize->width(), job.desktopSize->height(), RFB::pseudoEncodingDesktopSize);
        ++rectangleCount;
    }

    auto appendRaw = [&](const WebCore::IntRect& rect) {
        appendRectangleHeader(message, rect.x(), rect.y(), rect.width(), rect.height(), RFB::encodingRaw);
        appendRawPixels(message, job.framebuffer, rect, job.converter);
        ++rectangleCount;
    };
    for (const auto& rect : job.paddingRects)
        appendRaw(rect);

    switch (context.encoding) {
    case UpdateEncoding::Raw:
        for (const auto& rect : job.rects)
            appendRaw(rect);
        break;
    case UpdateEncoding::Tight:
        rectangleCount += context.tightEncoder->encode(message, job.framebuffer, job.rects.span(), job.converter);
        break;
    case UpdateEncoding::Zrle:
        rectangleCount += context.zrleEncoder->encode(message, job.framebuffer, job.rects.span(), job.converter);
        break;
    case UpdateEncoding::Zlib:
        rectangleCount += context.zlibEncoder->encode(message, job.framebuffer, job.rects.span(), job.converter);
        break;
    }

    RELEASE_ASSERT(rectangleCount <= 0xffff);
    message[2] = rectangleCount >> 8;
    message[3] = rectangleCount;
    return { WTF::move(message), rectangleCount };
}

void RFBSession::maybeSendFramebufferUpdate()
{
    if (m_state != State::Normal || !m_updateRequested)
        return;

    // One update at a time: new damage accumulates meanwhile (latest frame wins).
    if (m_encodingInFlight)
        return;

    // Never queue frames behind a slow client either.
    if (m_transport->hasPendingOutput()) {
        if (!m_outputBlockedSince)
            m_outputBlockedSince = MonotonicTime::now();
        return;
    }

    RefPtr controller = m_controller;
    if (!controller)
        return;

    if (!m_fullUpdateRequested && m_dirtyRegion.isEmpty())
        return;

    // Frame rate cap: too early for the next update; retry once allowed.
    if (auto minimumInterval = ScreencastServerManager::singleton().minimumUpdateInterval()) {
        auto now = MonotonicTime::now();
        auto nextAllowedUpdate = m_lastUpdateStart + *minimumInterval;
        if (now < nextAllowedUpdate) {
            if (!m_updateRateTimer) {
                m_updateRateTimer = makeUnique<RunLoop::Timer>(Ref { RunLoop::currentSingleton() }, "RFBSession::UpdateRateTimer"_s, [this] {
                    Ref protectedThis { *this };
                    maybeSendFramebufferUpdate();
                });
            }
            if (!m_updateRateTimer->isActive())
                m_updateRateTimer->startOneShot(nextAllowedUpdate - now);
            return;
        }
    }

    // Capturing reads the presented buffer, which is only guaranteed to be valid
    // on the main thread; everything else happens on the encoding queue.
    auto framebuffer = controller->updateFramebuffer();
    if (!framebuffer)
        return;

    // A new frame size needs one full update. Clients supporting DesktopSize
    // resize their framebuffer; for others the frame is cropped or padded.
    WebCore::IntSize frameSize { static_cast<int>(framebuffer->width), static_cast<int>(framebuffer->height) };
    bool frameSizeChanged = frameSize != m_lastSentFrameSize;
    bool sendDesktopSize = m_supportsDesktopSize && (framebuffer->width != m_framebufferWidth || framebuffer->height != m_framebufferHeight);
    if (sendDesktopSize) {
        m_framebufferWidth = std::min(framebuffer->width, 0xffffu);
        m_framebufferHeight = std::min(framebuffer->height, 0xffffu);
    }

    WebCore::IntRect framebufferBounds { 0, 0, static_cast<int>(m_framebufferWidth), static_cast<int>(m_framebufferHeight) };
    Vector<WebCore::IntRect> rects;
    if (m_fullUpdateRequested || frameSizeChanged || sendDesktopSize)
        rects = { framebufferBounds };
    else {
        m_dirtyRegion.intersect(framebufferBounds);
        rects = updateRectangles(m_dirtyRegion);
    }
    m_dirtyRegion = { };

    // Damage outside of the client's framebuffer: nothing to send yet.
    if (rects.isEmpty() && !sendDesktopSize)
        return;

    EncodingJob job { WTF::move(*framebuffer), m_converter, std::nullopt, { }, { } };
    if (sendDesktopSize)
        job.desktopSize = WebCore::IntSize(m_framebufferWidth, m_framebufferHeight);
    for (const auto& rect : rects) {
        // Only what's inside the frame is encoded with the session's encoding.
        auto inside = intersection(rect, job.framebuffer.bounds());
        if (!inside.isEmpty())
            job.rects.append(inside);
        WebCore::Region outsideFrame { rect };
        outsideFrame.subtract(inside);
        for (const auto& padding : outsideFrame.rects())
            job.paddingRects.append(padding);
    }

    m_updateRequested = false;
    m_fullUpdateRequested = false;
    m_lastSentFrameSize = frameSize;
    m_encodingInFlight = true;
    m_lastUpdateStart = MonotonicTime::now();

    if (!m_encodingQueue)
        m_encodingQueue = WorkQueue::create("RFB encoder"_s);
    m_encodingQueue->dispatch([context = m_encodingContext.copyRef(), job = WTF::move(job)] mutable {
        auto encodeStart = MonotonicTime::now();
        auto [message, rectangleCount] = encodeFramebufferUpdate(context.get(), job);
        auto encodeTime = MonotonicTime::now() - encodeStart;
        // Release the frame snapshot as soon as possible: while it's shared, the
        // controller has to copy the framebuffer to capture the next frame.
        job.framebuffer = { };
        RunLoop::mainSingleton().dispatch([context = WTF::move(context), message = WTF::move(message), rectangleCount, encodeTime] mutable {
            if (auto* session = context->session)
                session->didFinishEncoding(WTF::move(message), rectangleCount, encodeTime);
        });
    });
}

void RFBSession::didFinishEncoding(Vector<uint8_t>&& message, unsigned rectangleCount, Seconds encodeTime)
{
    Ref protectedThis { *this };
    m_encodingInFlight = false;
    if (m_state == State::Closed)
        return;

    ++m_stats.updates;
    m_stats.rectangles += rectangleCount;
    m_stats.bytes += message.size();
    m_stats.encodeTime += encodeTime;
    m_stats.maxEncodeTime = std::max(m_stats.maxEncodeTime, encodeTime);
    m_transport->send(WTF::move(message));

    // Client messages may have been held back while encoding (pixel format or encodings changes).
    processInput();
    maybeSendFramebufferUpdate();
}

void RFBSession::logStats()
{
    auto now = MonotonicTime::now();
    double seconds = (now - m_statsStart).seconds();
    if (seconds <= 0)
        return;

    auto stats = std::exchange(m_stats, { });
    if (m_outputBlockedSince) {
        stats.outputBlockedTime += now - *m_outputBlockedSince;
        m_outputBlockedSince = now;
    }
    ScreencastController::CaptureStats capture;
    if (RefPtr controller = m_controller)
        capture = controller->takeCaptureStats();
    m_statsStart = now;

    auto average = [](Seconds total, unsigned count) {
        return count ? total.milliseconds() / count : 0.;
    };
    g_message("Screencast/VNC stats: presented %.1f fps | sent %.1f updates/s, %.1f rects/update, %.2f MB/s | capture %.1f/s avg %.1f ms max %.1f ms %.1f Mpix/s | encode avg %.1f ms max %.1f ms | output blocked %.0f%%",
        capture.presentedFrames / seconds, stats.updates / seconds, stats.updates ? static_cast<double>(stats.rectangles) / stats.updates : 0., stats.bytes / seconds / (1024 * 1024),
        capture.captures / seconds, average(capture.captureTime, capture.captures), capture.maxCaptureTime.milliseconds(), capture.capturedPixels / seconds / 1e6,
        average(stats.encodeTime, stats.updates), stats.maxEncodeTime.milliseconds(),
        stats.outputBlockedTime.seconds() / seconds * 100);
}

} // namespace WebKit
