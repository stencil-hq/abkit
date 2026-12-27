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

#pragma once

// Shared-memory presentation and low-latency control arena between ABHost and
// a client process (macOS, Linux, Windows). An optional protocol upgrade
// advertised as `"shm"` in welcome.ops:
//
// - Control arena (`ctl`, fixed 640 KiB): lock-free header, dirty-rect list,
//   4096-entry SPSC input queue (~4s at 1 kHz), 64 KiB UTF-8 text ring for IME
//   commits, 256 KiB SPSC audio PCM ring, cursor/viewport/focus/mute state,
//   and pacing atomics.
// - Framebuffer arena (`<fbPrefix>.fb.<gen>`): single uncompressed 32-bit
//   framebuffer, over-allocated on growth so resizes inside capacity take zero
//   syscalls, written incrementally by dirty regions only, and shrunk via
//   generation swap on a deferred tick once sustained smaller.
// - Event trigger: Unix domain socket (POSIX) or auto-reset named events
//   (Windows). Only fired to wake a sleeping peer; once active, both sides
//   run a continuous active window at `targetFps` for `activeWindowMs` without
//   needing an OS event per frame.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <wpe/wpe-platform.h>

namespace AgentHost {

// Binary protocol constants shared verbatim with Rust clients (stencil-platform).
inline constexpr uint64_t shmArenaMagic = 0x414253484D303031ULL; // "ABSHM001"
inline constexpr uint32_t shmArenaVersion = 1;

inline constexpr uint32_t shmFlagFramebuffer = 1u << 0;
inline constexpr uint32_t shmFlagInput = 1u << 1;
inline constexpr uint32_t shmFlagAudio = 1u << 2;
inline constexpr uint32_t shmFlagPixelRgba8 = 1u << 3;

inline constexpr uint32_t shmPixelFormatBgra8 = 1;
inline constexpr uint32_t shmPixelFormatRgba8 = 2;

inline constexpr uint32_t shmAudioFormatF32LE = 1;

inline constexpr size_t shmMaxDirtyRects = 64;
inline constexpr size_t shmHeaderSize = 4096;
inline constexpr size_t shmInputRingOffset = 4096;
inline constexpr size_t shmInputRingCapacity = 4096; // Power of 2; 4096 * 64 = 256 KiB.
inline constexpr size_t shmInputRingBytes = shmInputRingCapacity * 64;
inline constexpr size_t shmTextRingOffset = shmInputRingOffset + shmInputRingBytes; // 266240
inline constexpr size_t shmTextRingBytes = 65536; // Power of 2; 64 KiB.
inline constexpr size_t shmAudioRingOffset = shmTextRingOffset + shmTextRingBytes; // 331776
inline constexpr size_t shmAudioRingBytes = 262144; // Power of 2; 256 KiB (~682 ms @ 48 kHz stereo f32).
inline constexpr size_t shmCtlArenaSize = 655360; // 640 KiB (page-aligned, 60 KiB reserved tail).

inline constexpr uint64_t shmDefaultFbMinBytes = 4ULL * 1024 * 1024;
inline constexpr uint64_t shmDefaultFbMaxBytes = 256ULL * 1024 * 1024;
inline constexpr uint32_t shmDefaultFps = 60;
inline constexpr uint32_t shmDefaultActiveMs = 1000;
inline constexpr uint32_t shmDefaultTrimDelayMs = 5000;

struct ShmRect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};
static_assert(sizeof(ShmRect) == 16);

enum class ShmInputKind : uint8_t {
    MouseMove = 1,
    MouseButton = 2,
    Wheel = 3,
    Key = 4,
    Text = 5,
    Touch = 6,
    Leave = 7,
};

inline constexpr uint8_t shmModShift = 1u << 0;
inline constexpr uint8_t shmModCtrl = 1u << 1;
inline constexpr uint8_t shmModAlt = 1u << 2;
inline constexpr uint8_t shmModMeta = 1u << 3;

inline constexpr uint16_t shmInputFlagPrecise = 1u << 0;
inline constexpr uint16_t shmInputFlagStop = 1u << 1;

struct ShmInputEvent {
    uint8_t kind;
    uint8_t action; // Button/Key: 0=up, 1=down, 2=repeat; Wheel: 0=gesture, 1=end, 2=notch; Touch: 0=down, 1=move, 2=up, 3=cancel.
    uint8_t button; // 0=none, 1=left, 2=middle, 3=right, 4=back, 5=forward.
    uint8_t modifiers;
    uint32_t clicks; // Click count for MouseButton, or touch id (as uint32_t) for Touch.
    uint32_t keycode; // Evdev hardware keycode (WPE receives keycode + 8).
    uint32_t keysym; // XKB keysym.
    uint64_t timestampUs;
    double x; // CSS px.
    double y; // CSS px.
    double dx; // CSS px.
    double dy; // CSS px.
    uint16_t textLen;
    uint16_t flags;
    uint32_t textOffset; // Starting offset in text ring (mod shmTextRingBytes).
};
static_assert(sizeof(ShmInputEvent) == 64);

struct ArenaHeader {
    // Cache line 0 (0..64): Identity & liveness.
    uint64_t magic;
    uint32_t version;
    uint32_t flags;
    std::atomic<uint32_t> hostPid;
    std::atomic<uint32_t> clientPid;
    std::atomic<uint32_t> hostAlive;
    std::atomic<uint32_t> clientAlive;
    uint64_t blockId;
    uint32_t ctlSize;
    uint32_t reserved0[5];

    // Cache line 1 (64..128): Event trigger & active-window pacing.
    std::atomic<uint32_t> targetFps;
    std::atomic<uint32_t> activeWindowMs;
    std::atomic<uint32_t> hostSleeping;
    std::atomic<uint32_t> clientSleeping;
    std::atomic<uint64_t> activitySeq;
    std::atomic<uint64_t> clientTickSeq;
    std::atomic<uint64_t> hostWakeCount;
    std::atomic<uint64_t> clientWakeCount;
    uint64_t reserved1[2];

    // Cache line 2 (128..192): Frame seqlock & dimensions.
    std::atomic<uint64_t> frameSeq;
    std::atomic<uint64_t> clientAckSeq;
    std::atomic<uint32_t> clientReading;
    uint32_t pixelFormat;
    uint32_t frameWidth;
    uint32_t frameHeight;
    uint32_t frameStride;
    uint32_t dirtyCount;
    uint32_t dirtyOverflow;
    uint32_t reserved2a;
    uint64_t frameTimestampUs;
    uint64_t fbUsed;

    // Cache line 3 (192..256): Framebuffer over-resize & deferred trim.
    std::atomic<uint32_t> fbGeneration;
    std::atomic<uint32_t> clientFbGeneration;
    std::atomic<uint64_t> fbCapacity;
    uint64_t fbMaxBytes;
    uint32_t fbTrimDelayMs;
    std::atomic<uint32_t> fbResizeCount;
    std::atomic<uint32_t> fbTrimCount;
    uint32_t reserved3a;
    uint64_t reserved3[3];

    // Cache line 4 (256..320): Fast viewport, focus, mute, cursor & telemetry.
    std::atomic<uint32_t> viewportSeq;
    std::atomic<uint32_t> viewportAckSeq;
    std::atomic<uint32_t> desiredWidth;
    std::atomic<uint32_t> desiredHeight;
    std::atomic<uint32_t> desiredScaleMilli;
    std::atomic<uint32_t> focusSeq;
    std::atomic<uint32_t> focusValue;
    std::atomic<uint32_t> mutedSeq;
    std::atomic<uint32_t> mutedValue;
    std::atomic<uint32_t> cursorSeq;
    std::atomic<uint32_t> droppedInputs;
    std::atomic<uint32_t> droppedAudioFrames;
    std::atomic<int32_t> scrollX;
    std::atomic<int32_t> scrollY;
    uint32_t reserved4[2];

    // Cache line 5 (320..384): Cursor name & input/text ring indices.
    char cursorName[32];
    std::atomic<uint64_t> inputWriteIdx;
    std::atomic<uint64_t> inputReadIdx;
    std::atomic<uint64_t> textWritePos;
    std::atomic<uint64_t> textReadPos;

    // Cache line 6 (384..448): Audio ring metadata & indices.
    std::atomic<uint32_t> audioSampleRate;
    std::atomic<uint32_t> audioChannels;
    std::atomic<uint32_t> audioFormat;
    std::atomic<uint32_t> audioFlags;
    std::atomic<uint64_t> audioWritePos;
    std::atomic<uint64_t> audioReadPos;
    uint64_t reserved6[4];

    // Dirty rects (448..1472).
    ShmRect dirtyRects[shmMaxDirtyRects];

    // Reserved header tail (1472..4096).
    uint8_t headerPad[shmHeaderSize - 448 - sizeof(ShmRect) * shmMaxDirtyRects];
};
static_assert(sizeof(ArenaHeader) == shmHeaderSize);
static_assert(offsetof(ArenaHeader, targetFps) == 64);
static_assert(offsetof(ArenaHeader, frameSeq) == 128);
static_assert(offsetof(ArenaHeader, fbGeneration) == 192);
static_assert(offsetof(ArenaHeader, viewportSeq) == 256);
static_assert(offsetof(ArenaHeader, cursorName) == 320);
static_assert(offsetof(ArenaHeader, audioSampleRate) == 384);
static_assert(offsetof(ArenaHeader, dirtyRects) == 448);

// Parameters parsed from the `"shm"` object of `present.to`.
struct ShmConfig {
    std::string ctl;
    std::string fbPrefix;
    // POSIX: Unix domain socket path; Windows: hostEvent and clientEvent names.
    std::string event;
    std::string hostEvent;
    std::string clientEvent;
    uint32_t flags { shmFlagFramebuffer | shmFlagInput };
    uint32_t fps { shmDefaultFps };
    uint32_t activeMs { shmDefaultActiveMs };
    uint32_t trimDelayMs { shmDefaultTrimDelayMs };
    uint64_t maxFbBytes { shmDefaultFbMaxBytes };
};

// Host side of one block's shared-memory arena.
class ShmChannel final : public std::enable_shared_from_this<ShmChannel> {
public:
    struct Handlers {
        // Called on the GLib main loop with each drained input event (and optional UTF-8 text).
        std::function<void(const ShmInputEvent&, std::string_view text)> input;
        // Called on the GLib main loop when the client updates desired viewport dimensions.
        std::function<void(uint32_t width, uint32_t height, double scale)> viewport;
        // Called on the GLib main loop when the client toggles focus or mute through the arena.
        std::function<void(bool)> focus;
        std::function<void(bool)> muted;
        // Called on the pump thread when display refresh ticks arrive.
        std::function<void()> ticked;
        // Called on the GLib main loop once when the peer disconnects or dies.
        std::function<void()> gone;
    };

    static std::shared_ptr<ShmChannel> connect(uint64_t blockId, const ShmConfig&, Handlers&&, std::string& error);
    ~ShmChannel();

    ShmChannel(const ShmChannel&) = delete;
    ShmChannel& operator=(const ShmChannel&) = delete;

    bool alive() const { return m_alive.load(std::memory_order_acquire); }
    bool carriesFrames() const { return (m_flags & shmFlagFramebuffer) != 0; }
    const std::string& identity() const { return m_ctlPath; }

    // Writes the changed regions of `buffer` into the shared framebuffer, over-resizing if needed
    // and scheduling a deferred trim when sustained oversized. Must be called on the main loop.
    bool presentFrame(WPEBuffer*, const WPERectangle* damageRects, guint damageRectsCount);

    // Records non-framebuffer frame activity (hybrid mode: zero-copy GPU carries frames, shm carries
    // input/ticks/cursor/audio) so the active window extends without extra OS events.
    void noteFrameActivity();

    // Publishes the current CSS cursor name into the arena and wakes the client if sleeping.
    void setCursor(const char* name);

    // Writes interleaved float32 PCM audio frames into the SPSC audio ring. Returns frames written.
    size_t writeAudio(const float* samples, size_t frameCount, uint32_t sampleRate, uint32_t channels);

    // Cleanly shuts down the channel, stops the pump thread, and releases all mappings.
    void close();

private:
    struct FbMapping {
        uint32_t generation { 0 };
        uint64_t capacity { 0 };
        uint8_t* data { nullptr };
        std::string path;
#if defined(_WIN32)
        void* handle { nullptr };
#else
        int fd { -1 };
#endif
    };

    ShmChannel(const ShmConfig&, Handlers&&);
    bool openPlatform(std::string& error);
    void closePlatform();

    // Framebuffer allocation, retirement, and deferred trim (main loop only).
    bool ensureFramebuffer(uint64_t neededBytes, bool& replaced);
    bool allocateFramebuffer(uint32_t generation, uint64_t capacityBytes, FbMapping& out, std::string& error);
    void unmapFramebuffer(FbMapping&, bool unlinkFile);
    void retireAcknowledgedFramebuffers();
    void maybeScheduleTrim(uint64_t neededBytes);
    void performDeferredTrim();
    uint64_t computeOverAllocCapacity(uint64_t neededBytes) const;

    // Event signaling & active-window pump loop.
    void pumpLoop();
    void signalClient(bool force = false);
    void signalHostSelf();
    void extendHostActive();
    void scheduleDrain();
    void drainOnMainLoop();
    void markGone();

    // Accessors into the mapped control arena.
    ArenaHeader* header() const { return reinterpret_cast<ArenaHeader*>(m_ctlData); }
    const ShmInputEvent* inputRing() const { return reinterpret_cast<const ShmInputEvent*>(m_ctlData + shmInputRingOffset); }
    const uint8_t* textRing() const { return m_ctlData + shmTextRingOffset; }
    uint8_t* audioRing() const { return m_ctlData + shmAudioRingOffset; }

    std::string m_ctlPath;
    std::string m_fbPrefix;
    std::string m_eventPath;
    std::string m_hostEventName;
    std::string m_clientEventName;
    uint32_t m_flags;
    uint32_t m_defaultFps;
    uint32_t m_defaultActiveMs;
    uint32_t m_trimDelayMs;
    uint64_t m_maxFbBytes;
    Handlers m_handlers;

    uint8_t* m_ctlData { nullptr };
#if defined(_WIN32)
    void* m_ctlHandle { nullptr };
    void* m_hostEvent { nullptr };
    void* m_clientEvent { nullptr };
    void* m_clientProcess { nullptr };
    void* m_stopEvent { nullptr };
#else
    int m_ctlFd { -1 };
    int m_sockFd { -1 };
    int m_selfPipe[2] { -1, -1 };
#endif

    // Active framebuffer & retired generations awaiting client acknowledgement (main loop).
    FbMapping m_fb;
    std::vector<FbMapping> m_retiredFbs;
    uint32_t m_lastFrameWidth { 0 };
    uint32_t m_lastFrameHeight { 0 };
    uint32_t m_lastFrameStride { 0 };
    bool m_hasWrittenFrame { false };

    // Deferred trim tracking (main loop).
    std::optional<std::chrono::steady_clock::time_point> m_oversizedSince;
    guint m_trimTimer { 0 };

    // State sequence tracking (main loop).
    uint32_t m_lastViewportSeq { 0 };
    uint32_t m_lastFocusSeq { 0 };
    uint32_t m_lastMutedSeq { 0 };

    // Pump thread coordination.
    std::atomic<bool> m_alive { false };
    std::atomic<bool> m_stopping { false };
    std::atomic<bool> m_drainScheduled { false };
    std::atomic<bool> m_hostActivityBump { false };
    std::thread m_pumpThread;
};

} // namespace AgentHost
