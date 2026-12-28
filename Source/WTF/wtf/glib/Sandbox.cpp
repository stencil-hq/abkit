/*
 * Copyright (C) 2021 Igalia S.L.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include <wtf/glib/Sandbox.h>

#include <gio/gio.h>
#include <wtf/FileSystem.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/glib/GRefPtr.h>
#include <wtf/text/CString.h>

namespace WTF {

bool isInsideFlatpak()
{
    static bool returnValue = g_file_test("/.flatpak-info", G_FILE_TEST_EXISTS);
    return returnValue;
}

#if ENABLE(BUBBLEWRAP_SANDBOX)
// The engine is relocatable: it runs on machines other than the one it was built on, so the
// programs its sandbox runs are looked up on the PATH first, then at the build's paths.
// Found once and kept for the process's lifetime; null when the machine has none.
static const char* findSandboxProgram(const char* name, const char* buildPath)
{
    if (char* found = g_find_program_in_path(name))
        return found;
    if (g_file_test(buildPath, G_FILE_TEST_IS_EXECUTABLE))
        return buildPath;
    return nullptr;
}

const char* bubblewrapExecutable()
{
    static const char* executable = findSandboxProgram("bwrap", BWRAP_EXECUTABLE);
    return executable;
}

const char* dbusProxyExecutable()
{
    static const char* executable = findSandboxProgram("xdg-dbus-proxy", DBUS_PROXY_EXECUTABLE);
    return executable;
}

// Whether bwrap can make the sandbox's namespaces here. It may be missing, or refused them
// (unprivileged user namespaces restricted, a container), and a sandbox that cannot start takes
// every web process with it, so bwrap is tried once first; where it fails, web processes run
// without the sandbox.
static bool bubblewrapWorks()
{
    static bool works = [] {
        const char* bwrap = bubblewrapExecutable();
        if (!bwrap) {
            WTFLogAlways("Bubblewrap is not installed, sandboxing will be disabled.");
            return false;
        }
        const char* bwrapArgs[] = {
            bwrap,
            "--ro-bind", "/", "/",
            "--proc", "/proc",
            "--dev", "/dev",
            "--unshare-all",
            "true",
            nullptr
        };
        int waitStatus = 0;
        gboolean spawnSucceeded = g_spawn_sync(nullptr, const_cast<char**>(bwrapArgs), nullptr,
            G_SPAWN_STDERR_TO_DEV_NULL, nullptr, nullptr, nullptr, nullptr, &waitStatus, nullptr);
        bool succeeded = spawnSucceeded && g_spawn_check_exit_status(waitStatus, nullptr);
        if (!succeeded)
            WTFLogAlways("Bubblewrap does not work here, sandboxing will be disabled.");
        return succeeded;
    }();
    return works;
}
#endif

bool isInsideSnap()
{
    // The "SNAP" environment variable is not unlikely to be set for/by something other
    // than Snap, so check a couple of additional variables to avoid false positives.
    // See: https://snapcraft.io/docs/environment-variables
    static bool returnValue = g_getenv("SNAP") && g_getenv("SNAP_NAME") && g_getenv("SNAP_REVISION");
    return returnValue;
}

bool shouldUseBubblewrap()
{
#if ENABLE(BUBBLEWRAP_SANDBOX)
    return !isInsideFlatpak() && !isInsideSnap() && bubblewrapWorks();
#else
    return false;
#endif
}

bool shouldUsePortal()
{
    static bool returnValue = []() -> bool {
        const char* usePortal = isInsideFlatpak() || isInsideSnap() ? "1" : g_getenv("WEBKIT_USE_PORTAL");
        return usePortal && usePortal[0] != '0';
    }();
    return returnValue;
}

struct FlatpakPortalProperties {
    int version { -1 };
    uint32_t supports { 0 };
};

static const FlatpakPortalProperties& flatpakPortalProperties()
{
    static FlatpakPortalProperties properties;
    static std::once_flag onceFlag;

    std::call_once(onceFlag, [] {
        GRefPtr<GDBusProxy> proxy = adoptGRef(g_dbus_proxy_new_for_bus_sync(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS, nullptr, "org.freedesktop.portal.Flatpak", "/org/freedesktop/portal/Flatpak", "org.freedesktop.portal.Flatpak", nullptr, nullptr));
        if (!proxy)
            return;
        if (GRefPtr<GVariant> version = adoptGRef(g_dbus_proxy_get_cached_property(proxy.get(), "version")))
            properties.version = g_variant_get_uint32(version.get());
        if (GRefPtr<GVariant> supports = adoptGRef(g_dbus_proxy_get_cached_property(proxy.get(), "supports")))
            properties.supports = g_variant_get_uint32(supports.get());
    });

    return properties;
}

bool checkFlatpakPortalVersion(int version)
{
    auto portalVersion = flatpakPortalProperties().version;
    return portalVersion != -1 && portalVersion >= version;
}

bool flatpakPortalSupportsExposePids()
{
    // FLATPAK_SPAWN_SUPPORT_FLAGS_EXPOSE_PIDS
    return flatpakPortalProperties().supports & (1 << 0);
}

const UTF8CString& sandboxedUserRuntimeDirectory()
{
    static LazyNeverDestroyed<UTF8CString> userRuntimeDirectory;
    static std::once_flag onceKey;
    std::call_once(onceKey, [] {
#if PLATFORM(GTK)
        static constexpr ASCIILiteral baseDirectory = "webkitgtk"_s;
#elif PLATFORM(WPE)
        static constexpr ASCIILiteral baseDirectory = "wpe"_s;
#else
        static constexpr ASCIILiteral baseDirectory = "javascriptcore"_s;
#endif
        userRuntimeDirectory.construct(FileSystem::pathByAppendingComponent(FileSystem::stringFromFileSystemRepresentation(g_get_user_runtime_dir()), baseDirectory).utf8());
    });
    return userRuntimeDirectory.get();
}

} // namespace WTF
