// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The headless platform: fonts with fixed metrics (every character is half an em wide, CJK a whole em), no image
// decoding, no drawing, and a run loop of its own. Tests use it for results that do not depend on the system's fonts;
// Linux and Windows use it until their ports exist.

#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

#include "base/string.hpp"
#include "webkit/display_list.hpp"
#include "webkit/platform.hpp"

namespace webkit::platform {

namespace {

class HeadlessFont final : public Font
{
public:
    explicit HeadlessFont(const FontDescription& d) : Font(d)
    {
        metrics.ascent = d.size * 0.8f;
        metrics.descent = d.size * 0.2f;
        metrics.lineGap = 0;
        metrics.xHeight = d.size * 0.5f;
        metrics.capHeight = d.size * 0.7f;
        metrics.spaceWidth = d.size * 0.5f;
        metrics.avgCharWidth = d.size * 0.5f;
    }

    float measure(std::string_view utf8) override
    {
        float w = 0;
        std::size_t i = 0;
        while (i < utf8.size()) {
            const std::uint32_t cp = nextCodePoint(utf8, i);
            w += cp >= 0x2E80 && cp <= 0xFFEF ? description.size : description.size * 0.5f;
        }
        return w;
    }
};

class HeadlessFonts final : public FontBackend
{
public:
    Font* font(const FontDescription& d) override
    {
        for (auto& f : fonts_)
            if (f->description == d)
                return f.get();
        fonts_.push_back(std::make_unique<HeadlessFont>(d));
        return fonts_.back().get();
    }
    bool registerFont(const std::string&, int, bool, const std::string&, const std::vector<std::pair<char32_t, char32_t>>&, int, float) override
    {
        return false;
    }

private:
    std::deque<std::unique_ptr<HeadlessFont>> fonts_;
};

class HeadlessRunLoop final : public RunLoop
{
public:
    void post(std::function<void()> task) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.push_back(std::move(task));
        wake_.notify_one();
    }

    std::uint64_t addTimer(double milliseconds, std::function<void()> task) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint64_t id = ++nextId_;
        timers_.emplace(Clock::now() + std::chrono::microseconds(std::int64_t(milliseconds * 1000)),
                        Timer{id, std::move(task)});
        wake_.notify_one();
        return id;
    }

    void cancelTimer(std::uint64_t id) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = timers_.begin(); it != timers_.end(); ++it) {
            if (it->second.id == id) {
                timers_.erase(it);
                return;
            }
        }
    }

    void run() override
    {
        std::unique_lock<std::mutex> lock(mutex_);
        stopped_ = false;
        while (!stopped_) {
            if (!tasks_.empty()) {
                auto task = std::move(tasks_.front());
                tasks_.pop_front();
                lock.unlock();
                task();
                lock.lock();
                continue;
            }
            if (!timers_.empty() && timers_.begin()->first <= Clock::now()) {
                auto task = std::move(timers_.begin()->second.task);
                timers_.erase(timers_.begin());
                lock.unlock();
                task();
                lock.lock();
                continue;
            }
            if (timers_.empty())
                wake_.wait(lock);
            else
                wake_.wait_until(lock, timers_.begin()->first);
        }
    }

    void stop() override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        wake_.notify_one();
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Timer
    {
        std::uint64_t id;
        std::function<void()> task;
    };
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> tasks_;
    std::multimap<Clock::time_point, Timer> timers_;
    std::uint64_t nextId_ = 0;
    bool stopped_ = false;
};

class HeadlessPlatform final : public Platform
{
public:
    RunLoop& runLoop() override { return loop_; }
    FontBackend& fonts() override { return fonts_; }
    std::shared_ptr<Image> decodeImage(const std::string&) override { return nullptr; }
    bool render(const DisplayList&, int, int, float, Bitmap&) override { return false; }
    std::string genericFamily(std::string_view generic) override { return std::string(generic); }

private:
    HeadlessRunLoop loop_;
    HeadlessFonts fonts_;
};

}  // namespace

Platform& headlessPlatform()
{
    static HeadlessPlatform* platform = new HeadlessPlatform();
    return *platform;
}

}  // namespace webkit::platform
