// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "page/download.hpp"

#include <cstdio>

#include "base/string.hpp"

namespace webkit {

namespace {

// -1 for a character that is not a hex digit.
int hexDigit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// The part after the last slash or backslash, without control characters; empty for "." and "..".
std::string baseName(std::string name)
{
    if (const std::size_t slash = name.find_last_of("/\\"); slash != std::string::npos)
        name.erase(0, slash + 1);
    std::string out;
    for (const char c : name)
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f)
            out += c;
    return out == "." || out == ".." ? std::string() : out;
}

// The value of parameter `key` of a header value: a token or a quoted string. False when it is not there.
bool parameter(std::string_view value, std::string_view key, std::string& out)
{
    std::size_t i = value.find(';');
    while (i != std::string_view::npos && i < value.size()) {
        ++i;
        while (i < value.size() && (value[i] == ' ' || value[i] == '\t'))
            ++i;
        const std::size_t eq = value.find('=', i);
        if (eq == std::string_view::npos)
            return false;
        std::string_view name = value.substr(i, eq - i);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
            name.remove_suffix(1);
        std::size_t j = eq + 1;
        while (j < value.size() && (value[j] == ' ' || value[j] == '\t'))
            ++j;
        std::string v;
        if (j < value.size() && value[j] == '"') {
            for (++j; j < value.size() && value[j] != '"'; ++j) {
                if (value[j] == '\\' && j + 1 < value.size())
                    ++j;
                v += value[j];
            }
            i = value.find(';', j);
        } else {
            i = value.find(';', j);
            v = std::string(value.substr(j, i == std::string_view::npos ? std::string_view::npos : i - j));
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
                v.pop_back();
        }
        if (equalsIgnoringCase(name, key)) {
            out = std::move(v);
            return true;
        }
    }
    return false;
}

class DownloadJob final : public Download, public std::enable_shared_from_this<DownloadJob>
{
public:
    DownloadJob(ResourceResponse&& r, const std::string& name, platform::RunLoop& mainLoop) : mainLoop_(mainLoop), response_(std::move(r))
    {
        url_.url = response_.url.href();
        url_.statusCode = response_.status;
        url_.mimeType = response_.mimeType;
        for (const auto& h : response_.headers)
            url_.headers.emplace_back(h.first, h.second);
        name_ = baseName(name);
        if (name_.empty())
            name_ = dispositionFilename(response_.header("content-disposition"));
        const std::string length = response_.header("content-length");
        if (!length.empty() && length.find_first_not_of("0123456789") == std::string::npos && length.size() < 18 &&
            response_.header("content-encoding").empty())
            expected_ = std::stoll(length);
    }

    ~DownloadJob() override
    {
        if (!done_) {
            // Nobody keeps the download: it stops, and its file goes.
            stream().cancel();
            removePart();
        }
    }

    void start()
    {
        stream().onChange = [weak = std::weak_ptr<DownloadJob>(shared_from_this())] {
            if (auto self = weak.lock())
                self->changed();
        };
    }

    const URLResponse& response() const override { return url_; }
    const std::string& suggestedFilename() const override { return name_; }
    std::int64_t expectedLength() const override { return expected_; }
    std::int64_t receivedLength() const override { return response_.stream ? response_.stream->received() : std::int64_t(response_.body.size()); }
    bool finished() const override { return done_; }

    bool setDestination(const std::string& path) override
    {
        if (done_ || !path_.empty() || path.empty() || !stream().setFile(path + ".download"))
            return false;
        path_ = path;
        if (stream().ended())
            changed();  // (all of the body came before the destination)
        return true;
    }

    void cancel() override
    {
        if (done_)
            return;
        stream().cancel();
        removePart();
        Error e{ErrorCanceled, "NSURLErrorDomain", "canceled", url_.url};
        finish(&e);
    }

private:
    BodyStream& stream()
    {
        if (!response_.stream) {
            // A body that is already here (a response that the page could show): the same path as a stream.
            response_.stream = std::make_shared<BodyStream>(mainLoop_);
            response_.stream->write(response_.body);
            response_.stream->end(std::string());
            std::string().swap(response_.body);
        }
        return *response_.stream;
    }

    void changed()
    {
        if (done_)
            return;
        std::string error;
        if (!stream().ended(&error)) {
            if (onProgress)
                onProgress(*this);
            return;
        }
        if (path_.empty() && error.empty())
            return;  // (complete, but no file yet: setDestination finishes it)
        if (error.empty() && std::rename((path_ + ".download").c_str(), path_.c_str()) != 0)
            error = "The file cannot be written.";
        if (!error.empty()) {
            removePart();
            Error e{ErrorNetwork, "NSURLErrorDomain", error, url_.url};
            finish(&e);
            return;
        }
        finish(nullptr);
    }

    void removePart()
    {
        if (!path_.empty())
            std::remove((path_ + ".download").c_str());
    }

    void finish(const Error* e)
    {
        done_ = true;
        if (auto f = std::move(onFinish))
            f(*this, e);
        onProgress = nullptr;
    }

    platform::RunLoop& mainLoop_;
    ResourceResponse response_;
    URLResponse url_;
    std::string name_;
    std::string path_;
    std::int64_t expected_ = -1;
    bool done_ = false;
};

}  // namespace

std::string dispositionFilename(std::string_view disposition)
{
    std::string v;
    if (parameter(disposition, "filename*", v)) {
        // charset'language'percent-encoded
        const std::size_t a = v.find('\'');
        const std::size_t b = a == std::string::npos ? a : v.find('\'', a + 1);
        if (b != std::string::npos) {
            const std::string charset = asciiLower(v.substr(0, a));
            std::string bytes;
            for (std::size_t i = b + 1; i < v.size(); ++i) {
                if (v[i] == '%' && i + 2 < v.size() && hexDigit(v[i + 1]) >= 0 && hexDigit(v[i + 2]) >= 0) {
                    bytes += char(hexDigit(v[i + 1]) * 16 + hexDigit(v[i + 2]));
                    i += 2;
                } else {
                    bytes += v[i];
                }
            }
            std::string name;
            if (charset == "utf-8") {
                name = bytes;
            } else if (charset == "iso-8859-1") {
                for (const char c : bytes) {
                    const unsigned char u = static_cast<unsigned char>(c);
                    if (u < 0x80) {
                        name += c;
                    } else {
                        name += char(0xc0 | (u >> 6));
                        name += char(0x80 | (u & 0x3f));
                    }
                }
            }
            if (std::string base = baseName(name); !base.empty())
                return base;
        }
    }
    if (parameter(disposition, "filename", v))
        return baseName(v);
    return std::string();
}

std::shared_ptr<Download> makeDownload(ResourceResponse&& response, const std::string& name, platform::RunLoop& mainLoop)
{
    auto job = std::make_shared<DownloadJob>(std::move(response), name, mainLoop);
    job->start();
    return job;
}

std::shared_ptr<Download> makeDownload(FetchResponse&& response, const std::string& name, platform::RunLoop& mainLoop)
{
    return makeDownload(responseFromFetch(std::move(response)), name, mainLoop);
}

}  // namespace webkit
