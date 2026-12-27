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

#include "Block.h"

#include "Display.h"

#include <cmath>
#include <set>

namespace AgentHost {

// Frames shown by a client. A presented block renders like a page on
// screen, and each frame's buffer goes to the client as it is (an IOSurface
// on macOS): the client is given each buffer once, then the frames drawn
// into it, and hands each back when it no longer shows it; only then is the
// buffer drawn into again. The engine says which buffers exist (it makes
// new ones at a new size), and the client is told of each it no longer has.
//
// On Windows a block is presented into a window of the client's instead: its
// web process presents into that window itself, and nothing goes to the
// client. Frames that still come as buffers are shown in it by the host.

std::shared_ptr<ShmChannel> Block::connectShmChannel(const Json& shmSpec, const Reply& reply)
{
    if (!shmSpec.isObject()) {
        reply->invalid("present: `shm` must be a configuration object");
        return nullptr;
    }
    if (auto version = shmSpec.numberMember("version"); version && *version != shmArenaVersion) {
        reply->unsupported("present: unsupported shm arena version");
        return nullptr;
    }
    ShmConfig config;
    if (auto ctl = shmSpec.stringMember("ctl"))
        config.ctl = *ctl;
    if (auto fbPrefix = shmSpec.stringMember("fbPrefix"))
        config.fbPrefix = *fbPrefix;
    if (auto event = shmSpec.stringMember("event"))
        config.event = *event;
    if (auto hostEvent = shmSpec.stringMember("hostEvent"))
        config.hostEvent = *hostEvent;
    if (auto clientEvent = shmSpec.stringMember("clientEvent"))
        config.clientEvent = *clientEvent;
    if (auto flags = shmSpec.numberMember("flags"); flags && *flags >= 0 && *flags <= UINT32_MAX)
        config.flags = static_cast<uint32_t>(*flags);
    if (auto fps = shmSpec.numberMember("fps"); fps && *fps >= 1 && *fps <= 240)
        config.fps = static_cast<uint32_t>(*fps);
    if (auto activeMs = shmSpec.numberMember("activeMs"); activeMs && *activeMs >= 50 && *activeMs <= 60000)
        config.activeMs = static_cast<uint32_t>(*activeMs);
    if (auto trimMs = shmSpec.numberMember("trimMs"); trimMs && *trimMs >= 100 && *trimMs <= 3600000)
        config.trimDelayMs = static_cast<uint32_t>(*trimMs);
    if (auto maxFb = shmSpec.numberMember("maxFbBytes"); maxFb && *maxFb >= static_cast<double>(shmDefaultFbMinBytes))
        config.maxFbBytes = static_cast<uint64_t>(*maxFb);

    ShmChannel::Handlers handlers;
    auto weakThis = weak_from_this();
    handlers.input = [weakThis](const ShmInputEvent& event, std::string_view text) {
        if (auto block = weakThis.lock())
            block->applyShmInput(event, text);
    };
    handlers.viewport = [weakThis](uint32_t width, uint32_t height, double scale) {
        if (auto block = weakThis.lock())
            block->applyShmViewport(width, height, scale);
    };
    handlers.focus = [weakThis](bool focused) {
        if (auto block = weakThis.lock())
            block->applyShmFocus(focused);
    };
    handlers.muted = [weakThis](bool muted) {
        if (auto block = weakThis.lock())
            block->applyShmMuted(muted);
    };
    handlers.ticked = [] {
        displayTicked();
    };

    std::string error;
    auto goneChannel = std::make_shared<std::weak_ptr<ShmChannel>>();
    handlers.gone = [weakThis, goneChannel] {
        auto block = weakThis.lock();
        auto channel = goneChannel->lock();
        if (block && channel)
            block->shmChannelGone(*channel);
    };
    auto channel = ShmChannel::connect(m_identifier, config, std::move(handlers), error);
    if (!channel) {
        reply->failed("present: " + error);
        return nullptr;
    }
    *goneChannel = channel;
    return channel;
}

void Block::shmChannelGone(const ShmChannel& channel)
{
    if (!m_presentation || m_presentation->shm.get() != &channel)
        return;
    // If shm was the sole presentation transport, end presentation; if paired with Mach/HWND, just detach shm.
    bool hasPrimary = !!m_presentation->client;
#if defined(_WIN32)
    hasPrimary = hasPrimary || !!m_presentation->window;
#endif
    if (!hasPrimary) {
        stopPresenting(false);
        return;
    }
    m_presentation->shm->close();
    m_presentation->shm.reset();
}

void Block::present(const Json& operation, const Reply& reply)
{
    auto to = operation.get("to");
    if (!to) {
        reply->invalid("present: `to` is a target or null");
        return;
    }
    if (to.isNull()) {
        stopPresenting(true);
        reply->ok();
        return;
    }
    if (!to.isObject()) {
        reply->invalid("present: `to` is a target object or null");
        return;
    }

    auto shmSpec = to.get("shm");
    bool hasShm = shmSpec && !shmSpec.isNull();
    auto machSpec = to.get("mach");
    bool hasMach = machSpec && !machSpec.isNull();
    auto hwndSpec = to.get("hwnd");
    bool hasHwnd = hwndSpec && !hwndSpec.isNull();

    // Pure shm presentation works on every platform (macOS, Linux, Windows).
    if (hasShm && !hasMach && !hasHwnd) {
        if (m_presentation && !m_presentation->client && m_presentation->shm && m_presentation->shm->alive()) {
            if (auto ctl = shmSpec.stringMember("ctl"); ctl && *ctl == m_presentation->shm->identity()) {
                reply->ok();
                return;
            }
        }
        auto shm = connectShmChannel(shmSpec, reply);
        if (!shm)
            return;
        auto presentation = std::make_unique<Presentation>();
        presentation->shm = std::move(shm);
        startPresenting(std::move(presentation));
        reply->ok();
        return;
    }

#if defined(_WIN32)
    if (hasHwnd) {
        // An HWND, as a number (sign-extended or not: only its low 32 bits mean something).
        double number = hwndSpec.isNumber() ? hwndSpec.toNumber() : 0;
        if (!number || number != std::floor(number) || std::abs(number) > 9007199254740992.0) {
            reply->invalid("present: `hwnd` is a window's handle, a number");
            return;
        }
        auto* window = reinterpret_cast<void*>(static_cast<intptr_t>(static_cast<int64_t>(number)));
        if (!PresentWindow::isWindow(window)) {
            reply->invalid("present: `hwnd` is no window");
            return;
        }
        if (m_presentation && m_presentation->window && m_presentation->window->window() == window && !hasShm && !m_presentation->shm) {
            reply->ok();
            return;
        }
        std::shared_ptr<ShmChannel> shm;
        if (hasShm) {
            shm = connectShmChannel(shmSpec, reply);
            if (!shm)
                return;
        }
        auto presentation = std::make_unique<Presentation>();
        presentation->window = std::make_unique<PresentWindow>(window);
        presentation->shm = std::move(shm);
        // updateCompositionSuppressed() gives the view the window.
        startPresenting(std::move(presentation));
        reply->ok();
        return;
    }
#endif

    if (m_identifier > UINT32_MAX) {
        reply->failed("present: the block's id does not fit the channel's 32 bits");
        return;
    }
    auto client = m_host.presentClient(to, reply);
    if (!client)
        return;
    if (m_presentation && m_presentation->client == client && !hasShm && !m_presentation->shm) {
        reply->ok();
        return;
    }
    std::shared_ptr<ShmChannel> shm;
    if (hasShm) {
        shm = connectShmChannel(shmSpec, reply);
        if (!shm)
            return;
    }
    auto presentation = std::make_unique<Presentation>();
    presentation->client = std::move(client);
    presentation->shm = std::move(shm);
    startPresenting(std::move(presentation));
    reply->ok();
}

void Block::startPresenting(std::unique_ptr<Presentation>&& presentation)
{
    stopPresenting(true);
    m_presentation = std::move(presentation);
    // Rendering again, the view gives its next frame at once.
    updateCompositionSuppressed();
    if (!m_cursor.empty()) {
        if (m_presentation->shm)
            m_presentation->shm->setCursor(m_cursor.c_str());
        auto event = eventOfType("cursor");
        event.setString("name", m_cursor);
        record(std::move(event));
    }
}

void Block::stopPresenting(bool tellClient)
{
    auto presentation = std::exchange(m_presentation, nullptr);
    if (!presentation)
        return;
    if (presentation->shm) {
        presentation->shm->close();
        presentation->shm.reset();
    }
    // What the client still showed is the view's again.
    for (auto& [identifier, buffer] : presentation->shown) {
        if (m_wpeView)
            wpe_view_buffer_released(m_wpeView, buffer.get());
    }
#if defined(_WIN32)
    // The window keeps the last frame the web process presented into it; the host's own window in it goes (with
    // `presentation`), and the buffer it showed is the view's again.
    if (presentation->window && m_wpeView) {
        wpe_view_set_native_window(m_wpeView, nullptr);
        if (presentation->latest)
            wpe_view_buffer_released(m_wpeView, presentation->latest.get());
    }
#endif
    if (tellClient && presentation->client && presentation->client->alive())
        presentation->client->sendBye(static_cast<uint32_t>(m_identifier));
    if (!m_closed)
        updateCompositionSuppressed();
}

bool Block::presentFrame(WPEBuffer* buffer, const WPERectangle* damageRects, guint damageRectsCount)
{
    auto& presentation = *m_presentation;
#if defined(_WIN32)
    if (presentation.window) {
        // The web process does not present into the window: it cannot, and the host shows the frame there, holding
        // its buffer until the next one. Or a capture took the window from it meanwhile: the frame is not shown.
        if (wpe_view_get_native_window(m_wpeView) != presentation.window->window())
            return false;
        if (!presentation.window->show(buffer)) {
            // The client destroyed its window: nothing shows the frame held either.
            if (auto held = std::exchange(presentation.latest, { })) {
                presentation.window->forget(held.get());
                wpe_view_buffer_released(m_wpeView, held.get());
            }
            return false;
        }
        if (presentation.shm)
            presentation.shm->noteFrameActivity();
        if (presentation.latest && presentation.latest.get() != buffer)
            wpe_view_buffer_released(m_wpeView, presentation.latest.get());
        presentation.latest = GRef<WPEBuffer>::retain(buffer);
        afterNextRefresh([view = GRef<WPEView>::retain(m_wpeView), buffer = GRef<WPEBuffer>::retain(buffer)] {
            wpe_view_buffer_rendered(view.get(), buffer.get());
        });
        return true;
    }
#endif

    // Shared-memory framebuffer path: standalone shm presentation, or fallback when a non-IOSurface buffer arrives
    // alongside an shm arena that carries frames.
    bool useShmFrame = !presentation.client;
#if defined(__APPLE__)
    if (presentation.client && !WPE_IS_BUFFER_IOSURFACE(buffer) && presentation.shm && presentation.shm->carriesFrames())
        useShmFrame = true;
#endif
    if (useShmFrame) {
        if (!presentation.shm || !presentation.shm->presentFrame(buffer, damageRects, damageRectsCount))
            return false;
        presentation.latest = GRef<WPEBuffer>::retain(buffer);
        // Dirty pixels are already written into the shared arena; pace the page's next frame by refresh and
        // immediately hand the WPE buffer back to WebKit afterwards.
        afterNextRefresh([view = GRef<WPEView>::retain(m_wpeView), buffer = GRef<WPEBuffer>::retain(buffer)] {
            wpe_view_buffer_rendered(view.get(), buffer.get());
            wpe_view_buffer_released(view.get(), buffer.get());
        });
        return true;
    }

    auto& client = *presentation.client;
#if defined(__APPLE__)
    if (!WPE_IS_BUFFER_IOSURFACE(buffer)) {
#else
    {
#endif
        g_warning("block %" G_GUINT64_FORMAT ": a frame in %s cannot be presented without copies, and is not", m_identifier, G_OBJECT_TYPE_NAME(buffer));
        return false;
    }
    auto block = static_cast<uint32_t>(m_identifier);
    uint32_t identifier;
    if (auto found = presentation.identifiers.find(buffer); found != presentation.identifiers.end())
        identifier = found->second;
    else {
        identifier = ++presentation.lastBuffer;
        if (!client.sendBuffer(block, identifier, buffer))
            return false;
        presentation.identifiers.emplace(buffer, identifier);
        presentation.buffers.emplace(identifier, GRef<WPEBuffer>::retain(buffer));
    }
    if (!client.sendFrame(block, identifier))
        return false;
    if (presentation.shm)
        presentation.shm->noteFrameActivity();
    presentation.shown[identifier] = GRef<WPEBuffer>::retain(buffer);
    presentation.latest = GRef<WPEBuffer>::retain(buffer);
    // On a display a frame is shown at the refresh after it came: the page's next frame is paced by that.
    afterNextRefresh([view = GRef<WPEView>::retain(m_wpeView), buffer = GRef<WPEBuffer>::retain(buffer)] {
        wpe_view_buffer_rendered(view.get(), buffer.get());
    });
    return true;
}

void Block::presentedBufferReleased(uint32_t buffer)
{
    if (!m_presentation || m_closed)
        return;
    auto found = m_presentation->shown.find(buffer);
    if (found == m_presentation->shown.end())
        return;
    auto released = std::move(found->second);
    m_presentation->shown.erase(found);
    wpe_view_buffer_released(m_wpeView, released.get());
}

void Block::presentedBuffersChanged(WPEBuffer** buffers, unsigned count)
{
    if (!m_presentation)
        return;
    std::set<WPEBuffer*> current(buffers, buffers + count);
    auto& presentation = *m_presentation;
#if defined(_WIN32)
    if (presentation.window) {
        if (presentation.latest && !current.count(presentation.latest.get())) {
            presentation.window->forget(presentation.latest.get());
            presentation.latest.clear();
        }
        return;
    }
#endif
    for (auto it = presentation.buffers.begin(); it != presentation.buffers.end();) {
        auto* buffer = it->second.get();
        if (current.count(buffer)) {
            ++it;
            continue;
        }
        auto identifier = it->first;
        presentation.shown.erase(identifier);
        if (presentation.latest.get() == buffer)
            presentation.latest.clear();
        presentation.identifiers.erase(buffer);
        it = presentation.buffers.erase(it);
        if (!presentation.client->sendGone(static_cast<uint32_t>(m_identifier), identifier))
            return;
    }
}

void Block::presentClientGone(const PresentClient& client)
{
    if (m_presentation && m_presentation->client.get() == &client)
        stopPresenting(false);
}

void Block::cursorChanged(const char* name)
{
    if (m_cursor == name)
        return;
    m_cursor = name;
    // Only a client showing the page sees its cursor.
    if (!m_presentation)
        return;
    if (m_presentation->shm)
        m_presentation->shm->setCursor(m_cursor.c_str());
    auto event = eventOfType("cursor");
    event.setString("name", m_cursor);
    record(std::move(event));
}

void Block::updateCompositionSuppressed()
{
    setFeature("CompositionSuppressed", m_capture ? !m_captureRenders : !m_presentation);
#if defined(_WIN32)
    // A capture takes its frames as buffers: meanwhile the web process presents nothing into the window, which
    // keeps the last frame.
    if (m_wpeView)
        wpe_view_set_native_window(m_wpeView, m_presentation && m_presentation->window && !m_capture ? m_presentation->window->window() : nullptr);
#endif
}

} // namespace AgentHost
