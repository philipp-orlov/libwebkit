// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The video and audio elements of a page: each has a player of the platform, which loads the file and plays it. The
// page reads the players on a timer, keeps the state that scripts see, sends the events and takes the frames.

#include <cmath>
#include <limits>

#include "base/string.hpp"
#include "page/page.hpp"

namespace webkit {

Page::Media* Page::mediaOf(Element& element, bool create)
{
    for (const auto& m : players_)
        if (m->element.get() == &element)
            return m.get();
    if (!create)
        return nullptr;
    players_.push_back(std::make_unique<Media>());
    Media& m = *players_.back();
    m.element = Ref<Element>(&element);
    m.muted = element.hasAttribute(names::muted);
    m.duration = std::numeric_limits<double>::quiet_NaN();
    return &m;
}

void Page::mediaEvent(Element& element, const char* type)
{
    auto alive = alive_;
    const std::uint64_t gen = generation_;
    platform_.runLoop().post([this, alive, gen, target = Ref<Element>(&element), type] {
        if (*alive && gen == generation_ && bindings_)
            fireSimpleEvent(*target, type);
    });
}

void Page::scheduleMediaTick(double milliseconds)
{
    if (mediaTimer_)
        return;
    mediaTimer_ = true;
    auto alive = alive_;
    platform_.runLoop().addTimer(milliseconds, [this, alive] {
        if (*alive)
            mediaTick();
    });
}

void Page::mediaLoad(Element& element)
{
    Media& m = *mediaOf(element, true);
    m.player.reset();
    m.src.clear();
    m.paused = true;
    m.ended = m.seeking = m.shown = false;
    m.readyState = m.networkState = m.error = 0;
    m.duration = std::numeric_limits<double>::quiet_NaN();
    if (ElementRare* r = element.rareIfExists(); r && (r->videoFrame || r->videoWidth)) {
        r->videoFrame.reset();
        r->videoWidth = r->videoHeight = 0;
        ++layoutEpoch_;
        invalidate();
    }
    // The source: the src attribute, else the first <source> child of a type that the platform plays.
    bool has = element.hasAttribute(names::src);
    std::string src(trimSpace(element.attribute(names::src)));
    for (Node* n = has ? nullptr : element.firstChild(); n; n = n->nextSibling()) {
        const Element* s = toElement(n);
        if (!s || !s->isHtml() || !s->hasTag(names::source) || !s->hasAttribute(names::src))
            continue;
        has = true;
        const std::string_view type = s->attribute(names::type);
        if (type.empty() || !platform_.canPlayMedia(type).empty()) {
            src = std::string(trimSpace(s->attribute(names::src)));
            break;
        }
    }
    if (!has)
        return;
    Url url = doc_->completeUrl(src);
    if (!src.empty() && url.valid && checkRequest(url, "video").empty()) {  // (mixed content: the player gets https)
        // The player of the system makes no request: it asks the loader for each byte range, as an image loads.
        platform::MediaFetch fetch;
        if (url.isHttp()) {
            const char* destination = element.hasTag(names::video) ? "video" : "audio";
            fetch = [this, alive = alive_, url, destination, from = Ref<Element>(&element)](std::uint64_t first, std::uint64_t last,
                                                                                          std::function<void(platform::MediaBytes&&)> done) {
                if (!*alive)
                    return;
                const std::string range = "bytes=" + std::to_string(first) + "-" + std::to_string(last);
                loadResource(url, [first, last, done = std::move(done)](ResourceResponse&& r) {
                    platform::MediaBytes b;
                    b.mimeType = r.mimeType;
                    if (r.mimeType.find("mpegurl") != std::string::npos) {  // (HLS: the system loads its parts itself)
                        done(std::move(b));
                        return;
                    }
                    if (r.status == 206) {
                        // Content-Range: bytes <first>-<last>/<total>
                        const std::string cr = r.header("Content-Range");
                        const std::size_t slash = cr.rfind('/');
                        b.ok = cr.rfind("bytes " + std::to_string(first) + "-", 0) == 0 && slash != std::string::npos;
                        b.total = b.ok ? std::strtoull(cr.c_str() + slash + 1, nullptr, 10) : 0;
                        b.ranges = true;
                        b.bytes = std::move(r.body);
                    } else if (r.ok() && first < r.body.size()) {  // (the server sends the whole file)
                        b.ok = true;
                        b.total = r.body.size();
                        b.bytes = r.body.substr(std::size_t(first), std::size_t(std::min<std::uint64_t>(last, r.body.size() - 1) - first + 1));
                    }
                    done(std::move(b));
                }, false, destination, from.get(), {{"Range", range}});
            };
        }
        m.player = platform_.createMediaPlayer(url.href(), std::move(fetch));
    }
    if (!m.player) {
        m.error = 4;  // MEDIA_ERR_SRC_NOT_SUPPORTED
        m.networkState = 3;
        mediaEvent(element, "error");
        return;
    }
    m.src = url.href();
    m.networkState = 2;
    m.player->setVolume(float(m.volume), m.muted);
    m.player->setRate(m.rate);
    mediaEvent(element, "loadstart");
    scheduleMediaTick(16);
}

bool Page::mediaPlay(Element& element)
{
    Media& m = *mediaOf(element, true);
    if (!m.player && !m.error)
        mediaLoad(element);
    if (!m.player)
        return false;
    if (m.ended) {
        m.ended = false;
        m.player->seek(0);
    }
    if (m.paused) {
        m.paused = false;
        m.shown = true;
        mediaEvent(element, "play");
        if (m.readyState >= 3)
            mediaEvent(element, "playing");
        m.player->play();
        invalidate();  // (its controls)
    }
    scheduleMediaTick(16);
    updatePlayingAudio();
    return true;
}

void Page::mediaPause(Element& element)
{
    Media* m = mediaOf(element, false);
    if (!m || !m->player || m->paused)
        return;
    m->paused = true;
    m->player->pause();
    mediaEvent(element, "timeupdate");
    mediaEvent(element, "pause");
    invalidate();  // (its controls)
    updatePlayingAudio();
}

void Page::mediaSeek(Element& element, double seconds)
{
    Media* m = mediaOf(element, false);
    if (!m || !m->player || m->readyState == 0 || std::isnan(seconds))
        return;
    seconds = std::max(0.0, std::isfinite(m->duration) ? std::min(seconds, m->duration) : seconds);
    m->seeking = true;
    m->ended = false;
    m->shown = true;
    m->seekTarget = seconds;
    m->seekStart = monotonicMilliseconds();
    m->framesUntil = m->seekStart + 1000;
    m->player->seek(seconds);
    mediaEvent(element, "seeking");
    scheduleMediaTick(16);
}

void Page::mediaSet(Element& element, double volume, bool muted, double rate)
{
    Media& m = *mediaOf(element, true);
    const bool sound = volume != m.volume || muted != m.muted;
    const bool speed = rate != m.rate;
    m.volume = volume;
    m.muted = muted;
    m.rate = rate;
    if (m.player && sound)
        m.player->setVolume(float(volume), muted);
    if (m.player && speed)
        m.player->setRate(rate);
    if (sound)
        mediaEvent(element, "volumechange");
    if (speed)
        mediaEvent(element, "ratechange");
    updatePlayingAudio();
}

bool Page::playingAudio() const
{
    for (const auto& m : players_)
        if (m->player && !m->paused && !m->muted && m->volume > 0)
            return true;
    return false;
}

void Page::updatePlayingAudio()
{
    const bool playing = playingAudio();
    if (playing == playingAudio_)
        return;
    playingAudio_ = playing;
    if (view_.uiDelegate)
        view_.uiDelegate->playingAudioChanged(view_, playing);
}

MediaInfo Page::mediaInfo(Element& element)
{
    MediaInfo info;
    info.duration = std::numeric_limits<double>::quiet_NaN();
    info.muted = element.hasAttribute(names::muted);
    const Media* m = mediaOf(element, false);
    if (!m)
        return info;
    info.paused = m->paused;
    info.ended = m->ended;
    info.seeking = m->seeking;
    info.muted = m->muted;
    info.readyState = m->readyState;
    info.networkState = m->networkState;
    info.error = m->error;
    info.duration = m->duration;
    info.volume = m->volume;
    info.rate = m->rate;
    info.src = m->src;
    if (const ElementRare* r = element.rareIfExists()) {
        info.width = r->videoWidth;
        info.height = r->videoHeight;
    }
    if (m->player && m->readyState) {
        const platform::MediaState s = m->player->state();
        info.time = m->seeking ? m->seekTarget : m->ended && std::isfinite(m->duration) ? m->duration : s.time;
        info.buffered = s.buffered;
    }
    return info;
}

void Page::mediaTick()
{
    mediaTimer_ = false;
    if (!doc_)
        return;
    const double now = monotonicMilliseconds();
    bool fast = false, slow = false;
    for (std::size_t i = 0; i < players_.size(); ++i) {
        Media& m = *players_[i];
        if (!m.player)
            continue;
        Element& e = *m.element;
        const bool video = e.hasTag(names::video);
        // An element that left the document plays no more. (One that never was in it does: new Audio(url).play().)
        if (e.isConnected() && &e.document() == doc_.get()) {
            m.connected = true;
        } else if (m.connected) {
            m.connected = false;
            mediaPause(e);
        }
        const platform::MediaState s = m.player->state();
        if (s.failed) {
            m.player.reset();
            m.error = 4;
            m.networkState = 3;
            m.readyState = 0;
            m.paused = true;
            mediaEvent(e, "error");
            continue;
        }
        if (!s.ready) {
            slow = true;
            continue;
        }
        if (m.readyState == 0) {
            m.readyState = 4;
            m.networkState = 1;
            m.duration = s.duration;
            m.framesUntil = now + 1000;
            if (video && s.width > 0 && s.height > 0) {
                // The size of the video is the size of its box now.
                ElementRare& r = e.rare();
                r.videoWidth = s.width;
                r.videoHeight = s.height;
                ++layoutEpoch_;
                invalidate();
            }
            for (const char* type : {"durationchange", "loadedmetadata", "loadeddata", "canplay", "canplaythrough"})
                mediaEvent(e, type);
            invalidate();  // (its controls)
            if (!m.paused)
                mediaEvent(e, "playing");
            else if (e.hasAttribute(names::autoplay) && m.muted && m.connected)
                mediaPlay(e);  // (as Safari: a video with sound does not start by itself)
        }
        if (m.seeking) {
            if (std::abs(s.time - m.seekTarget) < 0.3 || now - m.seekStart > 1000) {
                m.seeking = false;
                mediaEvent(e, "timeupdate");
                mediaEvent(e, "seeked");
                invalidate();
            }
            fast = true;
        }
        if (!m.paused) {
            if (s.ended && !m.seeking) {
                if (e.hasAttribute(names::loop)) {
                    m.player->seek(0);
                    m.player->play();
                } else {
                    m.ended = true;
                    m.paused = true;
                    m.player->pause();
                    for (const char* type : {"timeupdate", "pause", "ended"})
                        mediaEvent(e, type);
                    invalidate();
                }
            } else if (now - m.lastTimeUpdate >= 250) {
                m.lastTimeUpdate = now;
                mediaEvent(e, "timeupdate");
                if (e.hasAttribute(names::controls))
                    invalidate();  // (the time in its controls)
            }
            fast = true;
        }
        // The picture: the poster stays until the video plays or moves in time.
        if (video && (m.shown || !e.hasAttribute(names::poster)) && (!m.paused || now < m.framesUntil)) {
            ElementRare& r = e.rare();
            if (std::shared_ptr<platform::Image> frame = m.player->frame(); frame && frame != r.videoFrame) {
                r.videoFrame = std::move(frame);
                if (m.connected)
                    invalidate();
            }
            fast = true;
        }
    }
    if (fast || slow)
        scheduleMediaTick(fast ? 16 : 50);
    updatePlayingAudio();  // (at the end, or after an error)
}

}  // namespace webkit
