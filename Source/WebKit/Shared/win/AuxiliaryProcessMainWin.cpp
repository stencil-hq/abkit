/*
 * Copyright (C) 2018 Sony Interactive Entertainment Inc.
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
#include "AuxiliaryProcessMain.h"

#include <JavaScriptCore/ExecutableAllocator.h>
#include <wtf/text/StringToIntegerConversion.h>
#include <wtf/text/UTF8CStringView.h>
#include <wtf/win/WTFCRTDebug.h>
#include <windows.h>

namespace WebKit {

static void enablePerMonitorDpiAwareness()
{
    // Auxiliary processes (ABWebProcess, ABNetworkProcess, ABGPUProcess) do not
    // embed a manifest in the WPE port. Set Per-Monitor DPI Awareness v2 before
    // any window or Win32/ANGLE query so GetClientRect() and DXGI swap chains
    // see physical pixels matching a DPI-aware embedder's presentation window.
    // If a manifest already declared DPI awareness (e.g. the Win port),
    // SetProcessDpiAwarenessContext fails with ERROR_ACCESS_DENIED and must be
    // left as-is.
#ifdef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    if (::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)
        || ::GetLastError() == ERROR_ACCESS_DENIED)
        return;
#endif
    ::SetProcessDPIAware();
}

AuxiliaryProcessMainCommon::AuxiliaryProcessMainCommon()
{
    enablePerMonitorDpiAwareness();
}

void AuxiliaryProcess::platformInitialize(const AuxiliaryProcessInitializationParameters&)
{
    WTF::disableCRTDebugAssertDialog();
}

bool AuxiliaryProcessMainCommon::parseCommandLine(int argc, char** argv)
{
    auto arguments = unsafeMakeSpan(argv, argc);
    for (int i = 0; i < argc; i++) {
        auto argument = UTF8CStringView::unsafeFromUTF8(arguments[i]);
        if (argument == "-clientIdentifier"_s && i + 1 < argc)
            m_parameters.connectionIdentifier = IPC::Connection::Identifier { reinterpret_cast<HANDLE>(parseIntegerAllowingTrailingJunk<uint64_t>(StringView::fromLatin1(arguments[++i])).value_or(0)) };
        else if (argument == "-processIdentifier"_s && i + 1 < argc)
            m_parameters.processIdentifier = ObjectIdentifier<WebCore::ProcessIdentifierType>(parseIntegerAllowingTrailingJunk<uint64_t>(StringView::fromLatin1(arguments[++i])).value_or(0));
        else if (argument == "-configure-jsc-for-testing"_s)
            JSC::Config::configureForTesting();
        else if (argument == "-disable-jit"_s)
            JSC::ExecutableAllocator::disableJIT();
    }
    return true;
}

} // namespace WebKit
