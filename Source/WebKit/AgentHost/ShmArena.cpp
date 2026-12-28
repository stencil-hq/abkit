/*
 * Copyright (C) 2026 Stencil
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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "ShmArena.h"

#include "Utilities.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <glib.h>

#if defined(__APPLE__)
#include <IOSurface/IOSurfaceRef.h>
#endif

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace AgentHost {

using Clock = std::chrono::steady_clock;

static uint64_t alignUp(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

static uint64_t monotonicMicros()
{
    return static_cast<uint64_t>(g_get_monotonic_time());
}

// Copies `pixelCount` 32-bit BGRA pixels into `dst`, swizzling to RGBA when `toRgba` is true.
static void copyPixels(uint8_t* dst, const uint8_t* src, uint32_t pixelCount, bool toRgba)
{
    if (!toRgba) {
        std::memcpy(dst, src, static_cast<size_t>(pixelCount) * 4);
        return;
    }
    auto* d = reinterpret_cast<uint32_t*>(dst);
    const auto* s = reinterpret_cast<const uint32_t*>(src);
    for (uint32_t i = 0; i < pixelCount; i++) {
        uint32_t px = s[i];
        d[i] = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
    }
}

// Copies one rectangle `(x, y, w, h)` from `src` (`srcStride`) into `dst` (`dstStride`).
static void copyRect(uint8_t* dst, uint32_t dstStride, const uint8_t* src, uint32_t srcStride, const ShmRect& rect, bool toRgba)
{
    size_t xBytes = static_cast<size_t>(rect.x) * 4;
    for (uint32_t row = 0; row < rect.height; row++) {
        uint8_t* d = dst + static_cast<size_t>(rect.y + row) * dstStride + xBytes;
        const uint8_t* s = src + static_cast<size_t>(rect.y + row) * srcStride + xBytes;
        copyPixels(d, s, rect.width, toRgba);
    }
}

// Compares a single row of `width` pixels from BGRA `src` against existing `dst` (BGRA or RGBA),
// returning [firstChangedX, lastChangedX + 1) or {0, 0} if identical.
static std::pair<uint32_t, uint32_t> diffRow(const uint8_t* dst, const uint8_t* src, uint32_t width, bool dstIsRgba)
{
    if (!dstIsRgba) {
        if (!std::memcmp(dst, src, static_cast<size_t>(width) * 4))
            return { 0, 0 };
    }
    const auto* d = reinterpret_cast<const uint32_t*>(dst);
    const auto* s = reinterpret_cast<const uint32_t*>(src);
    auto equalAt = [d, s, dstIsRgba](uint32_t x) -> bool {
        uint32_t px = s[x];
        if (dstIsRgba)
            px = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
        return d[x] == px;
    };
    uint32_t first = 0;
    while (first < width && equalAt(first))
        first++;
    if (first == width)
        return { 0, 0 };
    uint32_t last = width - 1;
    while (last > first && equalAt(last))
        last--;
    return { first, last + 1 };
}

static bool rectCovers(const ShmRect& outer, const ShmRect& inner)
{
    return outer.x <= inner.x
        && outer.y <= inner.y
        && outer.x + outer.width >= inner.x + inner.width
        && outer.y + outer.height >= inner.y + inner.height;
}

static bool appendDirtyRect(ShmRect* rects, uint32_t& count, uint32_t& overflow, const ShmRect& rect)
{
    if (overflow || !rect.width || !rect.height)
        return true;
    for (uint32_t i = 0; i < count; i++) {
        if (rectCovers(rects[i], rect))
            return true;
        if (rectCovers(rect, rects[i])) {
            rects[i] = rect;
            return true;
        }
    }
    if (count < shmMaxDirtyRects) {
        rects[count++] = rect;
        return true;
    }
    overflow = 1;
    count = 0;
    return false;
}

// Waits briefly for a reader that is actively copying dirty rects out of the single framebuffer,
// bounded so a wedged or dead client can never stall ABHost.
static void waitForReaderBrief(ArenaHeader* header)
{
    if (!header->clientReading.load(std::memory_order_acquire))
        return;
    auto deadline = Clock::now() + std::chrono::milliseconds(2);
    while (header->clientReading.load(std::memory_order_acquire) && Clock::now() < deadline)
        std::this_thread::yield();
}

#if defined(_WIN32)
static std::wstring utf8ToWide(const std::string& text)
{
    if (text.empty())
        return { };
    int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0)
        return { };
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}
#endif

ShmChannel::ShmChannel(const ShmConfig& config, Handlers&& handlers)
    : m_ctlPath(config.ctl)
    , m_fbPrefix(config.fbPrefix)
    , m_eventPath(config.event)
    , m_hostEventName(config.hostEvent)
    , m_clientEventName(config.clientEvent)
    , m_flags(config.flags)
    , m_defaultFps(std::clamp(config.fps ? config.fps : shmDefaultFps, 1u, 240u))
    , m_defaultActiveMs(std::clamp(config.activeMs ? config.activeMs : shmDefaultActiveMs, 50u, 60000u))
    , m_trimDelayMs(config.trimDelayMs ? config.trimDelayMs : shmDefaultTrimDelayMs)
    , m_maxFbBytes(config.maxFbBytes ? config.maxFbBytes : shmDefaultFbMaxBytes)
    , m_handlers(std::move(handlers))
{
}

std::shared_ptr<ShmChannel> ShmChannel::connect(uint64_t blockId, const ShmConfig& config, Handlers&& handlers, std::string& error)
{
    if (config.ctl.empty()) {
        error = "shm: `ctl` names the control shared-memory object";
        return nullptr;
    }
    if ((config.flags & shmFlagFramebuffer) && config.fbPrefix.empty()) {
        error = "shm: `fbPrefix` names the framebuffer prefix when framebuffer sharing is enabled";
        return nullptr;
    }
    auto channel = std::shared_ptr<ShmChannel>(new ShmChannel(config, std::move(handlers)));
    if (!channel->openPlatform(error)) {
        channel->closePlatform();
        return nullptr;
    }

    auto* hdr = channel->header();
    if (hdr->magic != shmArenaMagic || hdr->version != shmArenaVersion || hdr->ctlSize < shmCtlArenaSize) {
        error = "shm: incompatible control arena header";
        channel->closePlatform();
        return nullptr;
    }

    hdr->blockId = blockId;
#if defined(_WIN32)
    hdr->hostPid.store(static_cast<uint32_t>(GetCurrentProcessId()), std::memory_order_relaxed);
#else
    hdr->hostPid.store(static_cast<uint32_t>(getpid()), std::memory_order_relaxed);
#endif
    if (!hdr->targetFps.load(std::memory_order_relaxed))
        hdr->targetFps.store(channel->m_defaultFps, std::memory_order_relaxed);
    if (!hdr->activeWindowMs.load(std::memory_order_relaxed))
        hdr->activeWindowMs.store(channel->m_defaultActiveMs, std::memory_order_relaxed);
    if (!hdr->fbTrimDelayMs)
        hdr->fbTrimDelayMs = channel->m_trimDelayMs;
    if (!hdr->fbMaxBytes)
        hdr->fbMaxBytes = channel->m_maxFbBytes;

    // Seed sequence mirrors from what the client may already have staged before connect.
    channel->m_lastViewportSeq = 0;
    channel->m_lastFocusSeq = 0;
    channel->m_lastMutedSeq = 0;

    hdr->hostSleeping.store(0, std::memory_order_relaxed);
    hdr->hostAlive.store(1, std::memory_order_release);
    channel->m_alive.store(true, std::memory_order_release);

    channel->m_pumpThread = std::thread([channel] {
        channel->pumpLoop();
    });
    return channel;
}

ShmChannel::~ShmChannel()
{
    close();
}

void ShmChannel::close()
{
    bool wasStopping = m_stopping.exchange(true, std::memory_order_acq_rel);
    if (wasStopping && !m_pumpThread.joinable() && !m_ctlData)
        return;

    m_alive.store(false, std::memory_order_release);
    if (auto timer = std::exchange(m_trimTimer, 0))
        g_source_remove(timer);

    if (m_ctlData) {
        header()->hostAlive.store(0, std::memory_order_release);
        signalClient(true);
    }
    signalHostSelf();
    if (m_pumpThread.joinable())
        m_pumpThread.join();

    unmapFramebuffer(m_fb, true);
    for (auto& retired : m_retiredFbs)
        unmapFramebuffer(retired, true);
    m_retiredFbs.clear();
    closePlatform();
}

bool ShmChannel::openPlatform(std::string& error)
{
#if defined(_WIN32)
    if (m_hostEventName.empty() || m_clientEventName.empty()) {
        error = "shm: Windows requires `hostEvent` and `clientEvent` names";
        return false;
    }
    auto ctlWide = utf8ToWide(m_ctlPath);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ctlWide.c_str());
    if (!mapping) {
        error = "shm: cannot open control file mapping (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, shmCtlArenaSize);
    if (!view) {
        CloseHandle(mapping);
        error = "shm: cannot map control arena (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    m_ctlHandle = mapping;
    m_ctlData = static_cast<uint8_t*>(view);

    auto hostEvWide = utf8ToWide(m_hostEventName);
    auto clientEvWide = utf8ToWide(m_clientEventName);
    m_hostEvent = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, hostEvWide.c_str());
    m_clientEvent = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, clientEvWide.c_str());
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_hostEvent || !m_clientEvent || !m_stopEvent) {
        error = "shm: cannot open shared wake events (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    uint32_t clientPid = header()->clientPid.load(std::memory_order_acquire);
    if (clientPid)
        m_clientProcess = OpenProcess(SYNCHRONIZE, FALSE, clientPid);
    return true;
#else
    if (m_eventPath.empty()) {
        error = "shm: POSIX requires `event` Unix socket path";
        return false;
    }
    m_ctlFd = ::open(m_ctlPath.c_str(), O_RDWR | O_CLOEXEC);
    if (m_ctlFd < 0) {
        error = "shm: cannot open control arena " + m_ctlPath + ": " + std::strerror(errno);
        return false;
    }
    struct stat st { };
    if (fstat(m_ctlFd, &st) < 0 || static_cast<size_t>(st.st_size) < shmCtlArenaSize) {
        error = "shm: control arena is smaller than expected";
        return false;
    }
    void* mapped = mmap(nullptr, shmCtlArenaSize, PROT_READ | PROT_WRITE, MAP_SHARED, m_ctlFd, 0);
    if (mapped == MAP_FAILED) {
        error = std::string("shm: cannot mmap control arena: ") + std::strerror(errno);
        return false;
    }
    m_ctlData = static_cast<uint8_t*>(mapped);

    int sock = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) {
        error = std::string("shm: cannot create event socket: ") + std::strerror(errno);
        return false;
    }
    fcntl(sock, F_SETFD, FD_CLOEXEC);
    struct sockaddr_un addr { };
    addr.sun_family = AF_UNIX;
    if (m_eventPath.size() >= sizeof(addr.sun_path)) {
        ::close(sock);
        error = "shm: event socket path too long";
        return false;
    }
    std::memcpy(addr.sun_path, m_eventPath.data(), m_eventPath.size() + 1);
    if (::connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        error = "shm: cannot connect event socket " + m_eventPath + ": " + std::strerror(errno);
        ::close(sock);
        return false;
    }
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0)
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    m_sockFd = sock;

    if (::pipe(m_selfPipe) < 0) {
        error = std::string("shm: cannot create self wake pipe: ") + std::strerror(errno);
        return false;
    }
    for (int fd : m_selfPipe) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0)
            fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    return true;
#endif
}

void ShmChannel::closePlatform()
{
#if defined(_WIN32)
    if (m_ctlData) {
        UnmapViewOfFile(m_ctlData);
        m_ctlData = nullptr;
    }
    auto closeHandle = [](void*& h) {
        if (h) {
            CloseHandle(static_cast<HANDLE>(h));
            h = nullptr;
        }
    };
    closeHandle(m_ctlHandle);
    closeHandle(m_hostEvent);
    closeHandle(m_clientEvent);
    closeHandle(m_clientProcess);
    closeHandle(m_stopEvent);
#else
    if (m_ctlData) {
        munmap(m_ctlData, shmCtlArenaSize);
        m_ctlData = nullptr;
    }
    auto closeFd = [](int& fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    };
    closeFd(m_ctlFd);
    closeFd(m_sockFd);
    closeFd(m_selfPipe[0]);
    closeFd(m_selfPipe[1]);
#endif
}

uint64_t ShmChannel::computeOverAllocCapacity(uint64_t neededBytes) const
{
    uint64_t minBytes = shmDefaultFbMinBytes;
    uint64_t over = std::max<uint64_t>(neededBytes + neededBytes / 2, neededBytes + (1ULL << 20));
    uint64_t rounded = alignUp(std::max(over, minBytes), 1ULL << 20);
    if (neededBytes > m_maxFbBytes)
        return alignUp(neededBytes, 65536);
    return std::min(rounded, alignUp(std::max(m_maxFbBytes, minBytes), 1ULL << 20));
}

bool ShmChannel::allocateFramebuffer(uint32_t generation, uint64_t capacityBytes, FbMapping& out, std::string& error)
{
    out = FbMapping { };
    out.generation = generation;
    out.capacity = capacityBytes;
    out.path = m_fbPrefix + ".fb." + std::to_string(generation);

#if defined(_WIN32)
    auto wide = utf8ToWide(out.path);
    DWORD hi = static_cast<DWORD>(capacityBytes >> 32);
    DWORD lo = static_cast<DWORD>(capacityBytes & 0xFFFFFFFFu);
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, hi, lo, wide.c_str());
    if (!handle) {
        error = "shm: CreateFileMappingW failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    void* view = MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(capacityBytes));
    if (!view) {
        CloseHandle(handle);
        error = "shm: MapViewOfFile failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    out.handle = handle;
    out.data = static_cast<uint8_t*>(view);
    return true;
#else
    int fd = ::open(out.path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = "shm: cannot create framebuffer " + out.path + ": " + std::strerror(errno);
        return false;
    }
    if (ftruncate(fd, static_cast<off_t>(capacityBytes)) < 0) {
        error = "shm: ftruncate failed: " + std::string(std::strerror(errno));
        ::close(fd);
        ::unlink(out.path.c_str());
        return false;
    }
    void* mapped = mmap(nullptr, static_cast<size_t>(capacityBytes), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        error = "shm: mmap framebuffer failed: " + std::string(std::strerror(errno));
        ::close(fd);
        ::unlink(out.path.c_str());
        return false;
    }
    out.fd = fd;
    out.data = static_cast<uint8_t*>(mapped);
    return true;
#endif
}

void ShmChannel::unmapFramebuffer(FbMapping& fb, bool unlinkFile)
{
    if (!fb.data)
        return;
#if defined(_WIN32)
    UnmapViewOfFile(fb.data);
    if (fb.handle)
        CloseHandle(static_cast<HANDLE>(fb.handle));
    fb.handle = nullptr;
    (void)unlinkFile;
#else
    munmap(fb.data, static_cast<size_t>(fb.capacity));
    if (fb.fd >= 0)
        ::close(fb.fd);
    fb.fd = -1;
    if (unlinkFile && !fb.path.empty())
        ::unlink(fb.path.c_str());
#endif
    fb.data = nullptr;
    fb.capacity = 0;
    fb.generation = 0;
    fb.path.clear();
}

void ShmChannel::retireAcknowledgedFramebuffers()
{
    if (!m_ctlData || m_retiredFbs.empty())
        return;
    uint32_t clientGen = header()->clientFbGeneration.load(std::memory_order_acquire);
    auto it = m_retiredFbs.begin();
    while (it != m_retiredFbs.end()) {
        if (it->generation < clientGen) {
            unmapFramebuffer(*it, true);
            it = m_retiredFbs.erase(it);
        } else
            ++it;
    }
    // Bound retained old mappings if a client stalls during rapid resizing.
    while (m_retiredFbs.size() > 4) {
        unmapFramebuffer(m_retiredFbs.front(), true);
        m_retiredFbs.erase(m_retiredFbs.begin());
    }
}

bool ShmChannel::ensureFramebuffer(uint64_t neededBytes, bool& replaced)
{
    replaced = false;
    retireAcknowledgedFramebuffers();
    if (m_fb.data && m_fb.capacity >= neededBytes)
        return true;

    uint32_t nextGen = m_fb.generation + 1;
    uint64_t capacity = computeOverAllocCapacity(neededBytes);
    FbMapping next;
    std::string error;
    if (!allocateFramebuffer(nextGen, capacity, next, error)) {
        g_warning("%s", error.c_str());
        return false;
    }
    if (m_fb.data)
        m_retiredFbs.push_back(std::move(m_fb));
    m_fb = std::move(next);
    replaced = true;
    m_oversizedSince.reset();
    if (auto timer = std::exchange(m_trimTimer, 0))
        g_source_remove(timer);
    return true;
}

void ShmChannel::maybeScheduleTrim(uint64_t neededBytes)
{
    if (!m_fb.data)
        return;
    uint64_t trimTarget = computeOverAllocCapacity(neededBytes);
    bool oversized = m_fb.capacity >= std::max<uint64_t>(8ULL << 20, neededBytes * 3)
        && m_fb.capacity >= trimTarget + (4ULL << 20);
    if (!oversized) {
        m_oversizedSince.reset();
        if (auto timer = std::exchange(m_trimTimer, 0))
            g_source_remove(timer);
        return;
    }
    if (m_oversizedSince)
        return;
    m_oversizedSince = Clock::now();
    uint32_t delayMs = header()->fbTrimDelayMs ? header()->fbTrimDelayMs : m_trimDelayMs;
    m_trimTimer = runAfter(delayMs, [weakThis = weak_from_this()] {
        if (auto self = weakThis.lock()) {
            self->m_trimTimer = 0;
            self->performDeferredTrim();
        }
    });
}

void ShmChannel::performDeferredTrim()
{
    if (!alive() || !m_ctlData || !m_fb.data || !m_hasWrittenFrame)
        return;
    auto* hdr = header();
    uint64_t needed = hdr->fbUsed;
    uint64_t trimTarget = computeOverAllocCapacity(needed);
    bool stillOversized = m_fb.capacity >= std::max<uint64_t>(8ULL << 20, needed * 3)
        && m_fb.capacity >= trimTarget + (4ULL << 20);
    if (!stillOversized) {
        m_oversizedSince.reset();
        return;
    }

    uint32_t nextGen = m_fb.generation + 1;
    FbMapping next;
    std::string error;
    if (!allocateFramebuffer(nextGen, trimTarget, next, error)) {
        g_warning("%s", error.c_str());
        return;
    }
    if (needed > 0)
        std::memcpy(next.data, m_fb.data, static_cast<size_t>(needed));

    m_retiredFbs.push_back(std::move(m_fb));
    m_fb = std::move(next);
    m_oversizedSince.reset();

    waitForReaderBrief(hdr);
    uint64_t seq = hdr->frameSeq.load(std::memory_order_relaxed);
    hdr->frameSeq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    hdr->fbGeneration.store(m_fb.generation, std::memory_order_relaxed);
    hdr->fbCapacity.store(m_fb.capacity, std::memory_order_relaxed);
    hdr->fbResizeCount.fetch_add(1, std::memory_order_relaxed);
    hdr->fbTrimCount.fetch_add(1, std::memory_order_relaxed);
    hdr->dirtyOverflow = 1;
    hdr->dirtyCount = 0;
    hdr->frameTimestampUs = monotonicMicros();

    std::atomic_thread_fence(std::memory_order_release);
    hdr->frameSeq.store(seq + 2, std::memory_order_release);
    hdr->activitySeq.fetch_add(1, std::memory_order_release);

    // Wake client so it maps the trimmed generation promptly and allows freeing the old mapping.
    extendHostActive();
    signalClient(true);
    retireAcknowledgedFramebuffers();
}

bool ShmChannel::presentFrame(WPEBuffer* buffer, const WPERectangle* damageRects, guint damageRectsCount)
{
    if (!alive() || !m_ctlData || !carriesFrames())
        return false;

    int rawWidth = wpe_buffer_get_width(buffer);
    int rawHeight = wpe_buffer_get_height(buffer);
    if (rawWidth <= 0 || rawHeight <= 0)
        return false;
    auto width = static_cast<uint32_t>(rawWidth);
    auto height = static_cast<uint32_t>(rawHeight);
    uint32_t dstStride = width * 4;
    uint64_t neededBytes = static_cast<uint64_t>(dstStride) * height;

    // Extract pixel source pointer without intermediate copies whenever possible.
    const uint8_t* srcData = nullptr;
    uint32_t srcStride = 0;
    size_t srcBytes = 0;
#if defined(__APPLE__)
    IOSurfaceRef lockedSurface = nullptr;
#endif

#if defined(__APPLE__)
    if (WPE_IS_BUFFER_IOSURFACE(buffer)) {
        auto* surface = wpe_buffer_iosurface_get_surface(WPE_BUFFER_IOSURFACE(buffer));
        if (surface && !IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr)) {
            lockedSurface = surface;
            srcData = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surface));
            srcStride = static_cast<uint32_t>(IOSurfaceGetBytesPerRow(surface));
            srcBytes = static_cast<size_t>(srcStride) * height;
        }
    }
#endif
    if (!srcData && WPE_IS_BUFFER_SHM(buffer)) {
        auto* shm = WPE_BUFFER_SHM(buffer);
        if (auto* bytes = wpe_buffer_shm_get_data(shm)) {
            gsize size = 0;
            srcData = static_cast<const uint8_t*>(g_bytes_get_data(bytes, &size));
            srcStride = wpe_buffer_shm_get_stride(shm);
            srcBytes = size;
        }
    }
    if (!srcData) {
        GError* error = nullptr;
        if (auto* bytes = wpe_buffer_import_to_pixels(buffer, &error)) {
            gsize size = 0;
            srcData = static_cast<const uint8_t*>(g_bytes_get_data(bytes, &size));
            srcBytes = size;
            srcStride = height ? static_cast<uint32_t>(size / height) : 0;
        } else {
            g_warning("shm: cannot read pixels from %s: %s", G_OBJECT_TYPE_NAME(buffer), takeError(error, "no pixels").c_str());
            return false;
        }
    }

    auto unlock = [&] {
#if defined(__APPLE__)
        if (lockedSurface) {
            IOSurfaceUnlock(lockedSurface, kIOSurfaceLockReadOnly, nullptr);
            lockedSurface = nullptr;
        }
#endif
    };

    if (!srcData || srcStride < width * 4 || srcBytes < static_cast<size_t>(srcStride) * height) {
        unlock();
        return false;
    }

    bool replaced = false;
    if (!ensureFramebuffer(neededBytes, replaced)) {
        unlock();
        return false;
    }

    auto* hdr = header();
    bool toRgba = (m_flags & shmFlagPixelRgba8) != 0;
    bool layoutChanged = replaced || !m_hasWrittenFrame || width != m_lastFrameWidth || height != m_lastFrameHeight || dstStride != m_lastFrameStride;

    // Decide dirty regions before locking seqlock when doing a software diff, so if zero pixels changed we skip the write entirely.
    std::vector<ShmRect> frameRects;
    bool frameOverflow = false;

    if (layoutChanged) {
        frameOverflow = true;
    } else if (damageRects && damageRectsCount > 0) {
        frameRects.reserve(std::min<size_t>(damageRectsCount, shmMaxDirtyRects));
        for (guint i = 0; i < damageRectsCount; i++) {
            int rx = std::max(damageRects[i].x, 0);
            int ry = std::max(damageRects[i].y, 0);
            int rx2 = std::min(damageRects[i].x + damageRects[i].width, rawWidth);
            int ry2 = std::min(damageRects[i].y + damageRects[i].height, rawHeight);
            if (rx2 <= rx || ry2 <= ry)
                continue;
            ShmRect clipped { static_cast<uint32_t>(rx), static_cast<uint32_t>(ry), static_cast<uint32_t>(rx2 - rx), static_cast<uint32_t>(ry2 - ry) };
            if (clipped.x == 0 && clipped.y == 0 && clipped.width == width && clipped.height == height) {
                frameOverflow = true;
                frameRects.clear();
                break;
            }
            if (frameRects.size() < shmMaxDirtyRects)
                frameRects.push_back(clipped);
            else {
                frameOverflow = true;
                frameRects.clear();
                break;
            }
        }
        if (!frameOverflow && frameRects.empty()) {
            unlock();
            maybeScheduleTrim(neededBytes);
            return true;
        }
    } else {
        // No damage rects supplied on an identical-size frame: diff in 32-row bands against existing shm pixels
        // so unchanged regions are never written and never uploaded by the client.
        constexpr uint32_t bandHeight = 32;
        uint64_t changedPixels = 0;
        uint64_t totalPixels = static_cast<uint64_t>(width) * height;
        for (uint32_t y0 = 0; y0 < height; y0 += bandHeight) {
            uint32_t y1 = std::min(y0 + bandHeight, height);
            uint32_t minX = width;
            uint32_t maxX = 0;
            uint32_t minY = y1;
            uint32_t maxY = 0;
            for (uint32_t y = y0; y < y1; y++) {
                auto [fx, lx] = diffRow(m_fb.data + static_cast<size_t>(y) * dstStride, srcData + static_cast<size_t>(y) * srcStride, width, toRgba);
                if (lx > fx) {
                    minX = std::min(minX, fx);
                    maxX = std::max(maxX, lx);
                    minY = std::min(minY, y);
                    maxY = std::max(maxY, y + 1);
                }
            }
            if (maxX > minX && maxY > minY) {
                ShmRect rect { minX, minY, maxX - minX, maxY - minY };
                changedPixels += static_cast<uint64_t>(rect.width) * rect.height;
                if (!frameOverflow && frameRects.size() < shmMaxDirtyRects && changedPixels * 10 <= totalPixels * 7)
                    frameRects.push_back(rect);
                else {
                    frameOverflow = true;
                    frameRects.clear();
                    break;
                }
            }
        }
        if (!frameOverflow && frameRects.empty()) {
            // Identical frame: nothing changed in memory!
            unlock();
            maybeScheduleTrim(neededBytes);
            return true;
        }
    }

    waitForReaderBrief(hdr);
    uint64_t seq = hdr->frameSeq.load(std::memory_order_relaxed);
    uint64_t acked = hdr->clientAckSeq.load(std::memory_order_acquire);
    hdr->frameSeq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);

    if (replaced) {
        hdr->fbGeneration.store(m_fb.generation, std::memory_order_relaxed);
        hdr->fbCapacity.store(m_fb.capacity, std::memory_order_relaxed);
        hdr->fbResizeCount.fetch_add(1, std::memory_order_relaxed);
    }

    hdr->pixelFormat = toRgba ? shmPixelFormatRgba8 : shmPixelFormatBgra8;
    hdr->frameWidth = width;
    hdr->frameHeight = height;
    hdr->frameStride = dstStride;
    hdr->fbUsed = neededBytes;
    hdr->frameTimestampUs = monotonicMicros();

    // If the client already consumed the previous frame, reset accumulated dirty rects;
    // otherwise union new dirty rects with unconsumed ones so skipped frames never leave stale regions.
    if (acked >= seq || layoutChanged) {
        hdr->dirtyCount = 0;
        hdr->dirtyOverflow = 0;
    }

    if (frameOverflow) {
        ShmRect full { 0, 0, width, height };
        copyRect(m_fb.data, dstStride, srcData, srcStride, full, toRgba);
        hdr->dirtyOverflow = 1;
        hdr->dirtyCount = 0;
    } else {
        for (const auto& rect : frameRects) {
            copyRect(m_fb.data, dstStride, srcData, srcStride, rect, toRgba);
            appendDirtyRect(hdr->dirtyRects, hdr->dirtyCount, hdr->dirtyOverflow, rect);
        }
    }

    unlock();

    m_lastFrameWidth = width;
    m_lastFrameHeight = height;
    m_lastFrameStride = dstStride;
    m_hasWrittenFrame = true;

    std::atomic_thread_fence(std::memory_order_release);
    hdr->frameSeq.store(seq + 2, std::memory_order_release);
    hdr->activitySeq.fetch_add(1, std::memory_order_release);

    extendHostActive();
    // Only signal the OS event if the client is sleeping OR a new framebuffer generation must be mapped.
    signalClient(replaced);
    maybeScheduleTrim(neededBytes);
    return true;
}

void ShmChannel::noteFrameActivity()
{
    if (!alive() || !m_ctlData)
        return;
    header()->activitySeq.fetch_add(1, std::memory_order_release);
    extendHostActive();
}

void ShmChannel::setCursor(const char* name)
{
    if (!alive() || !m_ctlData)
        return;
    auto* hdr = header();
    const char* text = name && *name ? name : "default";
    size_t len = std::min(std::strlen(text), sizeof(hdr->cursorName) - 1);
    uint32_t seq = hdr->cursorSeq.load(std::memory_order_relaxed);
    hdr->cursorSeq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(hdr->cursorName, text, len);
    hdr->cursorName[len] = '\0';
    std::atomic_thread_fence(std::memory_order_release);
    hdr->cursorSeq.store(seq + 2, std::memory_order_release);
    hdr->activitySeq.fetch_add(1, std::memory_order_release);
    extendHostActive();
    signalClient(false);
}

size_t ShmChannel::writeAudio(const float* samples, size_t frameCount, uint32_t sampleRate, uint32_t channels)
{
    if (!alive() || !m_ctlData || !(m_flags & shmFlagAudio) || !samples || !frameCount || !channels)
        return 0;
    auto* hdr = header();
    hdr->audioSampleRate.store(sampleRate, std::memory_order_relaxed);
    hdr->audioChannels.store(channels, std::memory_order_relaxed);
    hdr->audioFormat.store(shmAudioFormatF32LE, std::memory_order_relaxed);

    size_t frameBytes = static_cast<size_t>(channels) * sizeof(float);
    uint64_t writePos = hdr->audioWritePos.load(std::memory_order_relaxed);
    uint64_t readPos = hdr->audioReadPos.load(std::memory_order_acquire);
    uint64_t used = writePos - readPos;
    if (used >= shmAudioRingBytes) {
        hdr->droppedAudioFrames.fetch_add(static_cast<uint32_t>(frameCount), std::memory_order_relaxed);
        return 0;
    }
    size_t freeBytes = static_cast<size_t>(shmAudioRingBytes - used);
    size_t framesToWrite = std::min(frameCount, freeBytes / frameBytes);
    if (!framesToWrite) {
        hdr->droppedAudioFrames.fetch_add(static_cast<uint32_t>(frameCount), std::memory_order_relaxed);
        return 0;
    }
    if (framesToWrite < frameCount)
        hdr->droppedAudioFrames.fetch_add(static_cast<uint32_t>(frameCount - framesToWrite), std::memory_order_relaxed);

    size_t totalBytes = framesToWrite * frameBytes;
    const auto* src = reinterpret_cast<const uint8_t*>(samples);
    uint8_t* ring = audioRing();
    size_t offset = static_cast<size_t>(writePos & (shmAudioRingBytes - 1));
    size_t first = std::min(totalBytes, shmAudioRingBytes - offset);
    std::memcpy(ring + offset, src, first);
    if (totalBytes > first)
        std::memcpy(ring, src + first, totalBytes - first);

    hdr->audioWritePos.store(writePos + totalBytes, std::memory_order_release);
    hdr->activitySeq.fetch_add(1, std::memory_order_release);
    extendHostActive();
    signalClient(false);
    return framesToWrite;
}

void ShmChannel::signalClient(bool force)
{
    if (!m_ctlData)
        return;
    auto* hdr = header();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!force && !hdr->clientSleeping.load(std::memory_order_acquire))
        return;
    hdr->clientWakeCount.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    if (m_clientEvent)
        SetEvent(static_cast<HANDLE>(m_clientEvent));
#else
    if (m_sockFd >= 0) {
        uint8_t byte = 1;
        ssize_t ignored = ::write(m_sockFd, &byte, 1);
        (void)ignored;
    }
#endif
}

void ShmChannel::signalHostSelf()
{
#if defined(_WIN32)
    if (m_stopEvent)
        SetEvent(static_cast<HANDLE>(m_stopEvent));
#else
    if (m_selfPipe[1] >= 0) {
        uint8_t byte = 1;
        ssize_t ignored = ::write(m_selfPipe[1], &byte, 1);
        (void)ignored;
    }
#endif
}

void ShmChannel::extendHostActive()
{
    m_hostActivityBump.store(true, std::memory_order_release);
    if (m_ctlData && header()->hostSleeping.load(std::memory_order_acquire)) {
        // Wake pump thread only if parked, without touching the client's event.
#if defined(_WIN32)
        if (m_hostEvent)
            SetEvent(static_cast<HANDLE>(m_hostEvent));
#else
        if (m_selfPipe[1] >= 0) {
            uint8_t byte = 1;
            ssize_t ignored = ::write(m_selfPipe[1], &byte, 1);
            (void)ignored;
        }
#endif
    }
}

void ShmChannel::scheduleDrain()
{
    if (m_drainScheduled.exchange(true, std::memory_order_acq_rel))
        return;
    runOnMainLoop([weakThis = weak_from_this()] {
        if (auto self = weakThis.lock())
            self->drainOnMainLoop();
    });
}

void ShmChannel::drainOnMainLoop()
{
    m_drainScheduled.store(false, std::memory_order_release);
    if (!alive() || !m_ctlData)
        return;

    auto* hdr = header();
    retireAcknowledgedFramebuffers();

    // 1. Coalesced fast viewport update.
    uint32_t vpSeq = hdr->viewportSeq.load(std::memory_order_acquire);
    if (vpSeq != m_lastViewportSeq) {
        m_lastViewportSeq = vpSeq;
        uint32_t w = hdr->desiredWidth.load(std::memory_order_acquire);
        uint32_t h = hdr->desiredHeight.load(std::memory_order_acquire);
        uint32_t scaleMilli = hdr->desiredScaleMilli.load(std::memory_order_acquire);
        hdr->viewportAckSeq.store(vpSeq, std::memory_order_release);
        if (w >= 1 && w <= 16384 && h >= 1 && h <= 16384 && m_handlers.viewport) {
            double scale = scaleMilli ? static_cast<double>(scaleMilli) / 1000.0 : 1.0;
            m_handlers.viewport(w, h, scale);
        }
    }

    // 2. Focus & mute updates.
    uint32_t fSeq = hdr->focusSeq.load(std::memory_order_acquire);
    if (fSeq != m_lastFocusSeq) {
        m_lastFocusSeq = fSeq;
        if (m_handlers.focus)
            m_handlers.focus(hdr->focusValue.load(std::memory_order_acquire) != 0);
    }
    uint32_t mSeq = hdr->mutedSeq.load(std::memory_order_acquire);
    if (mSeq != m_lastMutedSeq) {
        m_lastMutedSeq = mSeq;
        if (m_handlers.muted)
            m_handlers.muted(hdr->mutedValue.load(std::memory_order_acquire) != 0);
    }

    // 3. Drain SPSC input ring buffer in order.
    if (m_flags & shmFlagInput) {
        uint64_t readIdx = hdr->inputReadIdx.load(std::memory_order_relaxed);
        uint64_t writeIdx = hdr->inputWriteIdx.load(std::memory_order_acquire);
        if (writeIdx - readIdx > shmInputRingCapacity) {
            // Writer somehow outran ring capacity: resync to oldest valid slot.
            readIdx = writeIdx - shmInputRingCapacity;
        }
        const auto* ring = inputRing();
        const uint8_t* textBuf = textRing();
        std::string textStorage;
        while (readIdx < writeIdx && alive()) {
            ShmInputEvent event = ring[readIdx & (shmInputRingCapacity - 1)];
            std::string_view textView;
            if (event.kind == static_cast<uint8_t>(ShmInputKind::Text) && event.textLen > 0) {
                size_t len = std::min<size_t>(event.textLen, shmTextRingBytes);
                size_t start = event.textOffset & (shmTextRingBytes - 1);
                size_t first = std::min(len, shmTextRingBytes - start);
                textStorage.resize(len);
                std::memcpy(textStorage.data(), textBuf + start, first);
                if (len > first)
                    std::memcpy(textStorage.data() + first, textBuf, len - first);
                textView = textStorage;
                hdr->textReadPos.fetch_add(len, std::memory_order_release);
            }
            readIdx++;
            hdr->inputReadIdx.store(readIdx, std::memory_order_release);
            if (m_handlers.input)
                m_handlers.input(event, textView);
        }
    }
}

void ShmChannel::markGone()
{
    if (!m_alive.exchange(false, std::memory_order_acq_rel))
        return;
    runOnMainLoop([weakThis = weak_from_this()] {
        if (auto self = weakThis.lock()) {
            if (auto gone = std::exchange(self->m_handlers.gone, nullptr))
                gone();
        }
    });
}

void ShmChannel::pumpLoop()
{
    auto* hdr = header();
    auto activeMs = [&] {
        return std::clamp(hdr->activeWindowMs.load(std::memory_order_relaxed), 50u, 60000u);
    };
    auto framePeriod = [&] {
        uint32_t fps = std::clamp(hdr->targetFps.load(std::memory_order_relaxed), 1u, 240u);
        return std::chrono::microseconds(1000000u / fps);
    };

    auto activeUntil = Clock::now() + std::chrono::milliseconds(activeMs());
    auto nextFrameTick = Clock::now();
    uint64_t lastActivitySeq = hdr->activitySeq.load(std::memory_order_acquire);
    uint64_t lastTickSeq = hdr->clientTickSeq.load(std::memory_order_acquire);
    uint32_t lastSeenViewport = 0;
    uint32_t lastSeenFocus = 0;
    uint32_t lastSeenMuted = 0;
    uint32_t lastSeenClientFbGen = hdr->clientFbGeneration.load(std::memory_order_acquire);
    Clock::time_point lastExternalTick { };

    auto hasPendingWork = [&]() -> bool {
        if (m_hostActivityBump.load(std::memory_order_acquire))
            return true;
        if (hdr->activitySeq.load(std::memory_order_acquire) != lastActivitySeq)
            return true;
        if (hdr->clientTickSeq.load(std::memory_order_acquire) != lastTickSeq)
            return true;
        if (hdr->inputReadIdx.load(std::memory_order_relaxed) != hdr->inputWriteIdx.load(std::memory_order_acquire))
            return true;
        if (hdr->viewportSeq.load(std::memory_order_acquire) != lastSeenViewport)
            return true;
        if (hdr->focusSeq.load(std::memory_order_acquire) != lastSeenFocus)
            return true;
        if (hdr->mutedSeq.load(std::memory_order_acquire) != lastSeenMuted)
            return true;
        if (hdr->clientFbGeneration.load(std::memory_order_acquire) != lastSeenClientFbGen)
            return true;
        return false;
    };

    while (!m_stopping.load(std::memory_order_acquire)) {
        if (!hdr->clientAlive.load(std::memory_order_acquire)) {
            markGone();
            return;
        }

        auto now = Clock::now();
        bool activity = false;

        if (m_hostActivityBump.exchange(false, std::memory_order_acq_rel))
            activity = true;

        uint64_t actSeq = hdr->activitySeq.load(std::memory_order_acquire);
        if (actSeq != lastActivitySeq) {
            lastActivitySeq = actSeq;
            activity = true;
        }

        // Handle explicit client VSync ticks.
        uint64_t tickSeq = hdr->clientTickSeq.load(std::memory_order_acquire);
        if (tickSeq != lastTickSeq) {
            lastTickSeq = tickSeq;
            lastExternalTick = now;
            activity = true;
            if (m_handlers.ticked)
                m_handlers.ticked();
        }

        // Handle input, viewport, focus, mute, or fb retirement.
        bool needDrain = false;
        if (hdr->inputReadIdx.load(std::memory_order_relaxed) != hdr->inputWriteIdx.load(std::memory_order_acquire))
            needDrain = true;
        uint32_t vp = hdr->viewportSeq.load(std::memory_order_acquire);
        if (vp != lastSeenViewport) {
            lastSeenViewport = vp;
            needDrain = true;
        }
        uint32_t foc = hdr->focusSeq.load(std::memory_order_acquire);
        if (foc != lastSeenFocus) {
            lastSeenFocus = foc;
            needDrain = true;
        }
        uint32_t mut = hdr->mutedSeq.load(std::memory_order_acquire);
        if (mut != lastSeenMuted) {
            lastSeenMuted = mut;
            needDrain = true;
        }
        uint32_t fbAck = hdr->clientFbGeneration.load(std::memory_order_acquire);
        if (fbAck != lastSeenClientFbGen) {
            lastSeenClientFbGen = fbAck;
            needDrain = true;
        }
        if (needDrain) {
            activity = true;
            scheduleDrain();
        }

        if (activity)
            activeUntil = now + std::chrono::milliseconds(activeMs());

        if (now < activeUntil) {
            // Hot active window: pace continuous updates at targetFps without requiring an OS event per frame.
            auto period = framePeriod();
            if (now >= nextFrameTick) {
                do {
                    nextFrameTick += period;
                } while (nextFrameTick <= now);
                // When shm owns frame presentation and the client isn't driving explicit VSync ticks,
                // pace WebKit at targetFps during the active window.
                if (carriesFrames() && m_handlers.ticked
                    && (lastExternalTick == Clock::time_point { } || now - lastExternalTick > std::chrono::milliseconds(200)))
                    m_handlers.ticked();
            }

            auto waitUntil = std::min(nextFrameTick, activeUntil);
            auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(waitUntil - Clock::now()).count();
            int timeoutMs = static_cast<int>(std::clamp<long long>(waitMs, 1, 50));

#if defined(_WIN32)
            HANDLE handles[3];
            DWORD count = 0;
            handles[count++] = static_cast<HANDLE>(m_hostEvent);
            handles[count++] = static_cast<HANDLE>(m_stopEvent);
            if (m_clientProcess)
                handles[count++] = static_cast<HANDLE>(m_clientProcess);
            DWORD waited = WaitForMultipleObjects(count, handles, FALSE, static_cast<DWORD>(timeoutMs));
            if (waited == WAIT_OBJECT_0 + 1)
                return;
            if (m_clientProcess && waited == WAIT_OBJECT_0 + 2) {
                markGone();
                return;
            }
#else
            struct pollfd fds[2] {
                { m_sockFd, POLLIN, 0 },
                { m_selfPipe[0], POLLIN, 0 },
            };
            int ready = ::poll(fds, 2, timeoutMs);
            if (ready > 0) {
                if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                    markGone();
                    return;
                }
                if (fds[0].revents & POLLIN) {
                    uint8_t sink[64];
                    while (true) {
                        ssize_t n = ::read(m_sockFd, sink, sizeof(sink));
                        if (n == 0) {
                            markGone();
                            return;
                        }
                        if (n < 0)
                            break;
                    }
                }
                if (fds[1].revents & POLLIN) {
                    uint8_t sink[64];
                    while (::read(m_selfPipe[0], sink, sizeof(sink)) > 0) { }
                }
            }
#endif
            continue;
        }

        // Idle: publish sleeping state, double-check queues with full barrier, then park in kernel.
        hdr->hostSleeping.store(1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (hasPendingWork()) {
            hdr->hostSleeping.store(0, std::memory_order_release);
            activeUntil = Clock::now() + std::chrono::milliseconds(activeMs());
            nextFrameTick = Clock::now();
            continue;
        }

#if defined(_WIN32)
        HANDLE handles[3];
        DWORD count = 0;
        handles[count++] = static_cast<HANDLE>(m_hostEvent);
        handles[count++] = static_cast<HANDLE>(m_stopEvent);
        if (m_clientProcess)
            handles[count++] = static_cast<HANDLE>(m_clientProcess);
        DWORD waited = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
        hdr->hostSleeping.store(0, std::memory_order_release);
        if (waited == WAIT_OBJECT_0 + 1)
            return;
        if (m_clientProcess && waited == WAIT_OBJECT_0 + 2) {
            markGone();
            return;
        }
        if (waited == WAIT_OBJECT_0)
            hdr->hostWakeCount.fetch_add(1, std::memory_order_relaxed);
#else
        struct pollfd fds[2] {
            { m_sockFd, POLLIN, 0 },
            { m_selfPipe[0], POLLIN, 0 },
        };
        int ready = ::poll(fds, 2, -1);
        hdr->hostSleeping.store(0, std::memory_order_release);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            markGone();
            return;
        }
        if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            markGone();
            return;
        }
        if (fds[0].revents & POLLIN) {
            hdr->hostWakeCount.fetch_add(1, std::memory_order_relaxed);
            uint8_t sink[64];
            while (true) {
                ssize_t n = ::read(m_sockFd, sink, sizeof(sink));
                if (n == 0) {
                    markGone();
                    return;
                }
                if (n < 0)
                    break;
            }
        }
        if (fds[1].revents & POLLIN) {
            uint8_t sink[64];
            while (::read(m_selfPipe[0], sink, sizeof(sink)) > 0) { }
        }
#endif
        activeUntil = Clock::now() + std::chrono::milliseconds(activeMs());
        nextFrameTick = Clock::now();
    }
}

} // namespace AgentHost
