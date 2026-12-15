# Remote screencast (VNC / noVNC / Web Inspector) for WPEPlatform views.
# Kept self-contained so it can live as a downstream patch.

list(APPEND WebKit_SOURCES
    UIProcess/wpe/Screencast/RFBPixelConverter.cpp
    UIProcess/wpe/Screencast/RFBSession.cpp
    UIProcess/wpe/Screencast/RFBTCPTransport.cpp
    UIProcess/wpe/Screencast/RFBTightEncoder.cpp
    UIProcess/wpe/Screencast/RFBZRLEEncoder.cpp
    UIProcess/wpe/Screencast/ScreencastController.cpp
    UIProcess/wpe/Screencast/ScreencastInputInjector.cpp
    UIProcess/wpe/Screencast/ScreencastParallel.cpp
    UIProcess/wpe/Screencast/ScreencastServerManager.cpp
    UIProcess/wpe/Screencast/ScreencastVNCServer.cpp
)

list(APPEND WebKit_PRIVATE_INCLUDE_DIRECTORIES
    "${WEBKIT_DIR}/UIProcess/wpe/Screencast"
)

if (USE_OPENSSL)
    list(APPEND WebKit_LIBRARIES OpenSSL::Crypto)
endif ()
